#include "platform/windows_compat.h"
#include "platform/process.h"
#include "script/script_engine.h"
#include "script/retail_commands.h"
#include "script/remote_debug.h"
#include "won/blowfish.h"
#include "script/console_extras.h"
#include "script/dso_opmap.h"
#include "script/dso_source_cache.h"
#include "sim/client_targets.h"
#include "render/commander_map.h"
#include "render/text_layout.h"
#include "sim/game_connection.h"
#include "sim/torque_math.h"
#include "sim/engine_classes.h"
#include "sim/sim_state.h"
#include "sim/sim_natives.h"
#include "sim/engine_object.h"
#include "sim/path_manager.h"
#include "sim/nav_graph.h"
#include "sim/projectile_aim.h"
#include "sim/net_string_table.h"
#include "sim/net_object.h"
#include "sim/containers.h"
#include "sim/game_base.h"
#include "sim/shape_base.h"
#include "sim/player.h"
#include "game/material_property_map.h"
#include "game/hud_clock.h"
#include <limits>
#include <SDL3/SDL_filesystem.h>
#include "script/conversion_parity.h"
#include "script/torquescript.h"
#include "script/mem_patch.h"
#include "core/t2_version.h"
#include "won/won_natives.h"
#include "won/won_runtime.h"
#include "core/console.h"
#include "core/console_args.h"
#include "core/config.h"
#include "core/engine.h"
#include "core/gui_geometry.h"
#include "core/input_parity.h"
#include "core/string_table.h"
#include "fs/path_policy.h"
#include "game/damage_parity.h"
#include "game/mission_parser.h"
#include "game/mission_discovery.h"
#include "game/demo.h"
#include "game/wind.h"
#include "game/terrain_register.h"
#include "stb_image.h"
#include "stb_image_write.h"
#include "render/environment_commands.h"
#include "net/master_query.h"
#include <fstream>
#include <numeric>
#include <sstream>
#include <stack>
#include <cstring>
#include <strings.h>
#include <cstdlib>
#include <climits>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <cmath>
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <unordered_map>
#include <filesystem>
#include <fnmatch.h>
#include <chrono>
#include <curl/curl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <cerrno>
#include <future>

static bool parseObjectId(const std::string& handle, int& id);

namespace {
std::string lowerName(const std::string& name) {
    std::string lower = name;
    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
    return lower;
}

struct WorldEditorSnapshot {
    struct State { std::string name, transform; Point3F scale{1,1,1}; bool hasScale=false; };
    std::vector<State> objects;
};
struct WorldEditorHistory {
    std::vector<WorldEditorSnapshot> undo;
    std::vector<WorldEditorSnapshot> redo;
};
std::unordered_map<std::string, WorldEditorHistory> s_worldEditorHistory;
struct TerrainEditorSnapshot {
    int size=0;
    std::vector<float> heights;
    std::vector<uint8_t> emptySquares,modifiedSquares,materialGroups,splatPixels0,splatPixels1;
};
struct TerrainEditorHistory { std::vector<TerrainEditorSnapshot> undo,redo; };
std::unordered_map<std::string,TerrainEditorHistory> s_terrainEditorHistory;
struct WorldEditorObjectCopy {
    World::WorldObject worldObject;
    ScriptMissionObject missionObject;
    Point3F origin{};
};
std::unordered_map<std::string, std::vector<WorldEditorObjectCopy>> s_worldEditorClipboard;
uint32_t s_worldEditorCopySerial = 0;
struct TerraformerNativeState {
    TerrainRegisters::Context context;
};
std::unordered_map<std::string,TerraformerNativeState> s_terraformerStates;
struct ScriptFileObjectState {
    std::string path,contents;
    size_t cursor=0;
    std::ofstream output;
    bool open=false;
};
std::unordered_map<std::string,ScriptFileObjectState> s_fileObjectStates;
struct TcpResolvedAddress {
    sockaddr_storage address{};
    socklen_t length=0;
    int family=0,type=0,protocol=0;
};
struct TcpResolveResult {
    int error=0;
    std::vector<TcpResolvedAddress> addresses;
};
struct ScriptTcpObjectState {
    int socket=-1;
    int listener=-1;
    bool connected=false;
    bool connecting=false;
    std::future<TcpResolveResult> resolver;
    std::vector<TcpResolvedAddress> resolvedAddresses;
    size_t nextAddress=0;
    std::string pending;
    std::string outgoing;
};
std::unordered_map<std::string,ScriptTcpObjectState> s_tcpObjectStates;
struct HttpRequestResult {
    CURLcode result=CURLE_FAILED_INIT;
    bool gotBody=false;
    std::vector<std::string> lines;
};
struct ScriptHttpRequestState {
    std::string object;
    std::future<HttpRequestResult> response;
};
std::unordered_map<std::string,ScriptHttpRequestState> s_httpObjectRequests;
enum class TcpConnectAttempt { Failed, Connecting, Connected };
TcpConnectAttempt beginNextTcpConnection(ScriptTcpObjectState& state) {
    while (state.nextAddress<state.resolvedAddresses.size()) {
        const TcpResolvedAddress& address=state.resolvedAddresses[state.nextAddress++];
        const int fd=torch_socket(address.family,address.type,address.protocol);
        if (fd<0) continue;
        const int oldFlags=torch_socket_fcntl(fd,F_GETFL,0);
        if (oldFlags<0||torch_socket_fcntl(fd,F_SETFL,oldFlags|O_NONBLOCK)<0) { torch_close_socket(fd); continue; }
        const int result=torch_connect(fd,(const sockaddr*)&address.address,address.length);
        if (result==0) {
            state.socket=fd; state.connected=true; state.connecting=false;
            return TcpConnectAttempt::Connected;
        }
        if (errno==EINPROGRESS) {
            state.socket=fd; state.connected=false; state.connecting=true;
            return TcpConnectAttempt::Connecting;
        }
        torch_close_socket(fd);
    }
    return TcpConnectAttempt::Failed;
}
bool flushNativeTcp(ScriptTcpObjectState& state) {
    while (!state.outgoing.empty()&&state.socket>=0) {
        const ssize_t sent=torch_send(state.socket,state.outgoing.data(),state.outgoing.size(),MSG_NOSIGNAL);
        if (sent>0) state.outgoing.erase(0,(size_t)sent);
        else if (sent<0&&errno==EINTR) continue;
        else if (sent<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) return true;
        else return false;
    }
    return true;
}
} // namespace


extern char** environ;

namespace {

static bool sameFieldName(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}

static bool sameObjectValue(const VMValue& a, const VMValue& b) {
    return a.type == b.type && a.toString() == b.toString();
}

static VMValue* findObjectField(ScriptObject* object, const std::string& name) {
    if (!object) return nullptr;
    auto it = object->fields.find(name); // FieldMap matches names case-insensitively
    return it == object->fields.end() ? nullptr : &it->second;
}

static ScriptObject* namedScriptObject(const std::string& name) {
    return name.empty() ? nullptr : ScriptEngine::instance().findObject(name.c_str());
}

// SimObject::getName: anonymous objects have none (an anonymous GUI control
// keeps an internal "_unnamed" registry name).
static std::string scriptObjectName(const ScriptObject* object) {
    if (!object || object->name.rfind("_unnamed", 0) == 0) return {};
    return object->name;
}

static bool providerObjectId(const std::string& value, int& id) {
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0' || parsed <= 0 || parsed > INT32_MAX) return false;
    id = (int)parsed;
    return true;
}

static VMValue providerField(const ScriptObjectState& state, const std::string& field) {
    if (sameFieldName(field, "datablock")) return VMValue(state.datablockId);
    if (sameFieldName(field, "class") || sameFieldName(field, "classname")) return VMValue(state.className);
    if (sameFieldName(field, "name")) return VMValue(state.name);
    if (sameFieldName(field, "shapeFile")) return VMValue(state.shapeName);
    if (sameFieldName(field, "skin")) return VMValue(state.skinName);
    if (sameFieldName(field, "profile")) return VMValue(state.profileName);
    if (sameFieldName(field, "type")) return VMValue(state.type);
    if (sameFieldName(field, "position")) {
        char value[96];
        snprintf(value, sizeof(value), "%g %g %g", state.position.x, state.position.y, state.position.z);
        return VMValue(value);
    }
    if (sameFieldName(field, "velocity")) {
        char value[96];
        snprintf(value, sizeof(value), "%g %g %g", state.velocity.x, state.velocity.y, state.velocity.z);
        return VMValue(value);
    }
    if (sameFieldName(field, "rotation")) {
        char value[128];
        snprintf(value, sizeof(value), "%g %g %g %g", state.rotation.x,
                 state.rotation.y, state.rotation.z, state.rotationW);
        return VMValue(value);
    }
    if (sameFieldName(field, "health") && state.hasHealth) return VMValue(state.health);
    if (sameFieldName(field, "maxHealth") && state.hasMaxHealth) return VMValue(state.maxHealth);
    if (sameFieldName(field, "energy") && state.hasEnergy) return VMValue(state.energy);
    if (sameFieldName(field, "damageState") && state.hasDamageState) return VMValue(state.damageState);
    if (sameFieldName(field, "repairRate")) return VMValue(state.repairRate);
    if (sameFieldName(field, "sensorGroup")) return VMValue(state.sensorGroup);
    if (sameFieldName(field, "jetting") && state.hasVehicleState) return VMValue(state.jetting ? 1 : 0);
    if (sameFieldName(field, "frozen") && state.hasVehicleState) return VMValue(state.frozen ? 1 : 0);
    if (sameFieldName(field, "braking") && state.hasVehicleState) return VMValue(state.braking ? 1 : 0);
    if (sameFieldName(field, "cloaked") && state.hasCloak) return VMValue(state.cloaked ? 1 : 0);
    if (sameFieldName(field, "headRotation") && state.hasHeadAngles) {
        char value[64];
        snprintf(value, sizeof(value), "%g %g", state.headPitch, state.headYaw);
        return VMValue(value);
    }
    if (sameFieldName(field, "barrelRotation") && state.hasTurretAim) {
        char value[64];
        snprintf(value, sizeof(value), "%g %g", state.barrelPitch, state.barrelYaw);
        return VMValue(value);
    }
    if (sameFieldName(field, "shieldLevel") && state.hasShield)
        return VMValue(state.shieldLevel);
    if (sameFieldName(field, "team")) return VMValue(state.teamId);
    if (sameFieldName(field, "state") || sameFieldName(field, "damageState")) return VMValue(state.state);
    return VMValue("");
}

// Torque's getField/getFieldCount units: delimited by tab or newline.
static std::vector<std::string> splitFields(const std::string& value) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find_first_of("\t\n", start);
        result.push_back(value.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return result;
}

// getRecord/getRecordCount/getRecords units: delimited by newline.
static std::vector<std::string> splitRecords(const std::string& value) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find('\n', start);
        result.push_back(value.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return result;
}

static std::vector<std::string> splitScriptWords(const std::string& value) {
    std::vector<std::string> result;
    size_t pos = 0;
    while (pos < value.size()) {
        while (pos < value.size() && std::isspace((unsigned char)value[pos])) ++pos;
        if (pos == value.size()) break;
        const size_t start = pos;
        while (pos < value.size() && !std::isspace((unsigned char)value[pos])) ++pos;
        result.push_back(value.substr(start, pos - start));
    }
    return result;
}

static std::string replaceAll(std::string value, const std::string& from,
                              const std::string& to) {
    if (from.empty()) return value;
    size_t pos = 0;
    while ((pos = value.find(from, pos)) != std::string::npos) {
        value.replace(pos, from.size(), to);
        pos += to.size();
    }
    return value;
}


static void clearScriptMissionState() {
    if (auto* taskList = ScriptEngine::instance().findObject("TaskList")) {
        taskList->fields["currentTaskClient"] = VMValue("");
        taskList->fields["currentAIObjective"] = VMValue("");
        taskList->fields["currentTaskIsTeam"] = VMValue("0");
        taskList->fields["currentTaskDescription"] = VMValue("");
    }
}

static bool parseFogColor(const std::vector<VMValue>& args, float& r, float& g,
                          float& b, float& a) {
    if (args.size() >= 4) {
        r = args[0].toFloat(); g = args[1].toFloat();
        b = args[2].toFloat(); a = args[3].toFloat();
        return true;
    }
    if (args.size() != 1) return false;
    return sscanf(args[0].toString().c_str(), "%f %f %f %f", &r, &g, &b, &a) == 4;
}

static VMValue setScriptFogDistance(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    auto& fog = Engine::instance().game().world().fog;
    fog.transitioning = false;
    const bool applied = applyFogDistance(fog.distance, fog.density, args[0].toFloat());
    if (applied) fog.enabled = true;
    return VMValue(applied ? 1 : 0);
}

static VMValue setScriptFogDensity(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    auto& fog = Engine::instance().game().world().fog;
    fog.transitioning = false;
    const bool applied = applyFogDensity(fog.distance, fog.density, args[0].toFloat());
    if (applied) fog.enabled = true;
    return VMValue(applied ? 1 : 0);
}

static VMValue setScriptFogColor(const std::vector<VMValue>& args) {
    float r, g, b, a;
    if (!parseFogColor(args, r, g, b, a)) return VMValue(0);
    auto& fog = Engine::instance().game().world().fog;
    fog.transitioning = false;
    const bool applied = applyFogColor(fog.color, r, g, b, a);
    if (applied) fog.enabled = true;
    return VMValue(applied ? 1 : 0);
}

static VMValue setScriptSkyColor(const std::vector<VMValue>& args) {
    float r, g, b, a = 1.0f;
    if (args.size() == 1) {
        if (sscanf(args[0].toString().c_str(), "%f %f %f %f", &r, &g, &b, &a) < 3) return VMValue(0);
    } else if (args.size() == 3 || args.size() == 4) {
        r = args[0].toFloat(); g = args[1].toFloat(); b = args[2].toFloat();
        if (args.size() == 4) a = args[3].toFloat();
    } else return VMValue(0);
    return VMValue(Engine::instance().game().world().setSkyColor({r, g, b, a}) ? 1 : 0);
}

static VMValue setScriptSkyMaterialList(const std::vector<VMValue>& args) {
    if (args.size() != 1) return VMValue(0);
    return VMValue(Engine::instance().game().world().setSkyMaterialList(args[0].toString()) ? 1 : 0);
}

static bool parseVector(const VMValue& value, Point3F& result) {
    return sscanf(value.toString().c_str(), "%f %f %f", &result.x, &result.y, &result.z) == 3;
}

static VMValue setScriptSunDirection(const std::vector<VMValue>& args) {
    Point3F direction;
    if (args.size() == 1 ? !parseVector(args[0], direction) : args.size() != 3) return VMValue(0);
    if (args.size() == 3) direction = {args[0].toFloat(), args[1].toFloat(), args[2].toFloat()};
    return VMValue(Engine::instance().game().world().setSunDirection(direction) ? 1 : 0);
}

static VMValue setScriptSunColor(const std::vector<VMValue>& args) {
    float r, g, b, a = 1.0f;
    if (args.size() == 1) {
        if (sscanf(args[0].toString().c_str(), "%f %f %f %f", &r, &g, &b, &a) < 3) return VMValue(0);
    } else if (args.size() == 3 || args.size() == 4) {
        r = args[0].toFloat(); g = args[1].toFloat(); b = args[2].toFloat();
        if (args.size() == 4) a = args[3].toFloat();
    } else return VMValue(0);
    return VMValue(Engine::instance().game().world().setSunColor({r, g, b, a}) ? 1 : 0);
}

static VMValue setScriptSunAmbient(const std::vector<VMValue>& args) {
    float r, g, b, a = 1.0f;
    if (args.size() == 1) {
        if (sscanf(args[0].toString().c_str(), "%f %f %f %f", &r, &g, &b, &a) < 3) return VMValue(0);
    } else if (args.size() == 3 || args.size() == 4) {
        r = args[0].toFloat(); g = args[1].toFloat(); b = args[2].toFloat();
        if (args.size() == 4) a = args[3].toFloat();
    } else return VMValue(0);
    return VMValue(Engine::instance().game().world().setSunAmbient({r, g, b, a}) ? 1 : 0);
}

static VMValue setScriptFogTransition(const std::vector<VMValue>& args) {
    if (args.size() < 2) return VMValue(0);
    ColorF color{};
    const ColorF* colorPtr = nullptr;
    if (args.size() >= 3) {
        float r, g, b, a = 1.0f;
        if (args.size() == 3 && sscanf(args[2].toString().c_str(), "%f %f %f %f", &r, &g, &b, &a) >= 3)
            color = {r, g, b, a};
        else if (args.size() == 5) {
            r = args[2].toFloat(); g = args[3].toFloat(); b = args[4].toFloat();
            color = {r, g, b, a};
        } else return VMValue(0);
        colorPtr = &color;
    }
    return VMValue(Engine::instance().game().world().setFogTransition(
        args[0].toFloat() / 1000.0f, args[1].toFloat(), colorPtr) ? 1 : 0);
}

static VMValue setScriptWaterLevel(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    const std::string target = args.size() > 1 ? args[0].toString() : "";
    const float level = args.back().toFloat();
    return VMValue(Engine::instance().game().world().setWaterLevel(target, level) ? 1 : 0);
}

static VMValue setScriptWaterType(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    const std::string target = args.size() > 1 ? args[0].toString() : "";
    int type = 0;
    if (!parseWaterType(args.back().toString(), type)) return VMValue(0);
    return VMValue(Engine::instance().game().world().setWaterType(target, type) ? 1 : 0);
}

static VMValue setScriptWaterOpacity(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    const std::string target = args.size() > 1 ? args[0].toString() : "";
    return VMValue(Engine::instance().game().world().setWaterOpacity(target, args.back().toFloat()) ? 1 : 0);
}

static VMValue setScriptWaterColor(const std::vector<VMValue>& args) {
    if (args.empty()) return VMValue(0);
    const bool targeted = args.size() == 2;
    const std::string target = targeted ? args[0].toString() : "";
    const std::string value = targeted ? args[1].toString() : args[0].toString();
    float r = 0, g = 0, b = 0, a = 1;
    if (targeted || args.size() == 1) {
        if (sscanf(value.c_str(), "%f %f %f %f", &r, &g, &b, &a) < 3) return VMValue(0);
    } else if (args.size() == 3 || args.size() == 4) {
        r = args[0].toFloat(); g = args[1].toFloat(); b = args[2].toFloat();
        if (args.size() == 4) a = args[3].toFloat();
    } else return VMValue(0);
    ColorF color{r, g, b, a};
    if (!applyWaterColor(color, r, g, b) || !applyWaterOpacity(color.a, a)) return VMValue(0);
    return VMValue(Engine::instance().game().world().setWaterColor(target, color) ? 1 : 0);
}

static VMValue setScriptPrecipitation(const std::vector<VMValue>& args) {
    if (args.size() != 2) return VMValue(0);
    return VMValue(Engine::instance().game().world().setPrecipitation(args[0].toInt(), args[1].toFloat()) ? 1 : 0);
}

static VMValue setScriptPrecipitationEnabled(const std::vector<VMValue>& args) {
    if (args.size() != 1) return VMValue(0);
    return VMValue(Engine::instance().game().world().setPrecipitationEnabled(args[0].toBool()) ? 1 : 0);
}

static VMValue setScriptPrecipitationType(const std::vector<VMValue>& args) {
    if (args.size() != 1) return VMValue(0);
    return VMValue(Engine::instance().game().world().setPrecipitationType(args[0].toInt()) ? 1 : 0);
}

static VMValue setScriptPrecipitationWind(const std::vector<VMValue>& args) {
    Point3F velocity;
    if (args.size() == 1 ? !parseVector(args[0], velocity) : args.size() != 3) return VMValue(0);
    if (args.size() == 3) velocity = {args[0].toFloat(), args[1].toFloat(), args[2].toFloat()};
    return VMValue(Engine::instance().game().world().setPrecipitationWind(velocity) ? 1 : 0);
}

static VMValue setScriptPrecipitationBox(const std::vector<VMValue>& args) {
    if (args.size() != 2) return VMValue(0);
    return VMValue(Engine::instance().game().world().setPrecipitationBox(args[0].toFloat(), args[1].toFloat()) ? 1 : 0);
}

static VMValue setScriptLightning(const std::vector<VMValue>& args) {
    if (args.size() != 1) return VMValue(0);
    return VMValue(Engine::instance().game().world().setLightningEnabled(args[0].toBool()) ? 1 : 0);
}

static VMValue strikeScriptLightning(const std::vector<VMValue>& args) {
    if (!args.empty()) return VMValue(0);
    return VMValue(Engine::instance().game().world().strikeLightning() ? 1 : 0);
}
}

// === VMValue ===
int32_t VMValue::toInt() const {
    switch (type) {
        case Int: return i;
        case Float: return (int32_t)f;
        case String: return atoi(str.c_str());
        default: return 0;
    }
}

float VMValue::toFloat() const {
    switch (type) {
        case Int: return (float)i;
        case Float: return (float)f;
        case String: return (float)atof(str.c_str());
        default: return 0.0f;
    }
}

double VMValue::toDouble() const {
    switch (type) {
        case Int: return (double)i;
        case Float: return f;
        case String: return atof(str.c_str());
        default: return 0.0;
    }
}

std::string VMValue::toString() const {
    switch (type) {
        case Int: return std::to_string(i);
        case Float: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%g", f);
            return buf;
        }
        case String: return str;
        default: return "";
    }
}

bool VMValue::toBool() const {
    switch (type) {
        case Int: return i != 0;
        case Float: return f != 0.0;
        case String: {
            std::string value = str;
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            return !value.empty() && value != "0" && value != "false";
        }
        default: return false;
    }
}

// === ScriptObject ===
ScriptObject* findScriptObject(const char* name) {
    auto& objs = ScriptEngine::instance().objects;
    auto it = objs.find(StringTable::instance().insert(name));
    if (it != objs.end()) return it->second;
    for (const auto& [objectName, object] : objs)
        if (sameFieldName(objectName, name ? name : "")) return object;
    return nullptr;
}

// === VirtualMachine ===
struct VMContext {
    DSOFile* dso{};
    uint32_t ip{};
    std::vector<VMValue> exprStack;
    std::unordered_map<std::string, VMValue> locals;
    std::string curVarName;
    ScriptObject* curObject{};
    // Objects being built by nested `new`: curNewObject is the one under
    // construction (SETCUROBJECT_NEW), createStack the registered enclosing ones.
    struct NewObject { ScriptObject* obj; bool datablock; VMValue id; };
    ScriptObject* curNewObject{};
    bool curNewIsDatablock{};
    std::vector<NewObject> createStack;
    std::string curFieldName;
    VMValue result;

    // Array index for SETCURVAR_ARRAY
    std::string curArrayKey;

    // Torque's string stack: ADVANCE_STR* finish a segment, REWIND_STR joins the
    // last two. The segment under construction is the top of the expression stack.
    std::vector<std::string> strSegs;
    std::vector<size_t> strBase;  // expression-stack height when each segment was finished
};

struct ArgFrame {
    std::vector<VMValue> args;
};

struct VirtualMachine::Impl {
    ScriptEngine* engine;
    std::vector<DSOFile*> loaded;
    std::stack<VMContext> callStack;
    std::unordered_map<std::string, VMValue> globals;
    std::unordered_map<std::string, NativeFunc> natives;
    std::vector<ArgFrame> argFrames;

    // Current variable/object/field context
    std::string curVar;
    ScriptObject* curObj{};
    std::string curField;

    Impl(ScriptEngine* e) : engine(e) {}
};

VirtualMachine::VirtualMachine(ScriptEngine* engine) : impl(new Impl(engine)) {}
VirtualMachine::~VirtualMachine() {
    for (auto dso : impl->loaded) delete dso;
    delete impl;
}

void VirtualMachine::registerNativeFunction(const char* name, NativeFunc fn) {
    impl->natives[name] = std::move(fn);
}

bool VirtualMachine::unloadScript(const char* name) {
    if (!name) return false;
    bool removed = false;
    for (auto it = impl->loaded.begin(); it != impl->loaded.end();) {
        if (*it && (*it)->filename == name) {
            RemoteDebug::forgetCompiledFile(*it);
            delete *it;
            it = impl->loaded.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    return removed;
}

VMValue VirtualMachine::getVariable(const char* name) {
    auto it = impl->globals.find(name);
    if (it != impl->globals.end()) return it->second;
    auto* item = Console::instance().find(name);
    if (item && item->type == Console::ConsoleItem::Variable)
        return VMValue(item->value.c_str());
    return VMValue(0);
}

void VirtualMachine::setVariable(const char* name, const VMValue& val) {
    impl->globals[name] = val;
    Console::instance().setVariable(name, val.toString().c_str());
}

ScriptObject* VirtualMachine::getObject(const char* name) {
    return ScriptEngine::instance().findObject(name);
}

void VirtualMachine::addObject(ScriptObject* obj) {
    if (!obj) return;
    ScriptEngine::instance().addObject(obj);
}

bool VirtualMachine::loadScript(const uint8_t* data, size_t size, const char* name) {
    auto* dso = new DSOFile;
    DSOReader reader;
    if (!reader.read(data, size, *dso)) {
        Console::instance().printf(LogLevel::Warn, "VM: failed to load DSO: %s", name ? name : "unknown");
        delete dso;
        return false;
    }
    if (dsoOpMapCandidates(dso->version).empty()) {
        Console::instance().printf(LogLevel::Warn,
                                   "VM: unsupported DSO version %u: %s",
                                   dso->version, name ? name : "unknown");
        delete dso;
        return false;
    }

    // Decode the code stream into slots, then pick the opcode numbering that
    // decodes it (version 140 is ambiguous between 24834 and the demo).
    // Each code slot is either a byte opcode or an extended opcode (0xFF + u32).
    const uint8_t* code = dso->code.data();
    size_t codeLen = dso->code.size();
    uint32_t ip = 0;
    std::vector<uint32_t> opcodes;
    std::vector<uint32_t> ips;

    // Decode opcodes from raw code
    const uint8_t* cp = code;
    size_t cl = codeLen;
    while (cl > 0 && ip < dso->codeSize) {
        uint32_t op = *cp++;
        cl--;
        if (op == 0xFF && cl >= 4) {
            op = *(const uint32_t*)cp;
            cp += 4; cl -= 4;
        }
        opcodes.push_back(op);
        ips.push_back(ip);
        ip++;
    }

    dso->opMap = dsoSelectOpMap(dso->version, opcodes);
    if (!dso->opMap) {
        Console::instance().printf(LogLevel::Warn,
                                   "VM: DSO v%u does not decode under any known opcode map: %s",
                                   dso->version, name ? name : "unknown");
        delete dso;
        return false;
    }
    // Identifier operands are stored as ident-table fixups: patch each listed slot
    // with its string offset once, and keep the slots for execute().
    for (const auto& [slot, stringOffset] : dso->identTable)
        if (slot < opcodes.size()) opcodes[slot] = stringOffset;
    dso->opcodes = opcodes;

    // Now walk opcodes looking for OP_FUNC_DECL
    size_t i = 0;
    while (i < opcodes.size()) {
        const uint32_t op = dso->opMap->canonical(opcodes[i]);
        uint32_t curIp = ips[i];

        switch (static_cast<DSOOpcode>(op & 0xFF)) {
            case DSOOpcode::OP_FUNC_DECL: {
                DSOFunction fn;
                // Args: nameIdx, nsIdx, packageIdx, hasBody, endAddr, argc,
                // [argNameIdxs...]. Tribes 2/TURD has no separate varargs slot.
                if (i + 6 < opcodes.size()) {
                    uint32_t nameIdx = opcodes[i + 1];
                    uint32_t nsIdx = opcodes[i + 2];
                    uint32_t pkgIdx = opcodes[i + 3];
                    uint32_t hasBody = opcodes[i + 4];
                    uint32_t endAddr = opcodes[i + 5];
                    uint32_t argc = opcodes[i + 6];

                    fn.name = reader.globalString(*dso, nameIdx);
                    // TURD uses zero as the no-namespace/no-package sentinel;
                    // offset zero in the packed string table is also a valid
                    // function name, so only these two fields need sentinel
                    // handling.
                    fn.ns = nsIdx == 0 ? "" : reader.globalString(*dso, nsIdx);
                    fn.package = pkgIdx == 0 ? "" : reader.globalString(*dso, pkgIdx);
                    fn.startIp = curIp;
                    fn.endIp = endAddr;
                    fn.argc = argc;
                    fn.hasVarArgs = false;

                    // Read arg names
                    uint32_t argStart = i + 7;
                    for (uint32_t a = 0; a < argc && argStart + a < opcodes.size(); a++) {
                        fn.argNames.push_back(reader.globalString(*dso, opcodes[argStart + a]));
                    }

                    dso->functions.push_back(fn);
                    // A namespaced function is only Namespace::name: a bare
                    // call must not reach IRCClient::connect.
                    if (fn.ns.empty()) dso->funcMap[fn.name] = &dso->functions.back();
                    else dso->funcMap[fn.ns + "::" + fn.name] = &dso->functions.back();

                    Console::instance().printf(LogLevel::Debug, "VM: func %s (ip=%u, end=%u, argc=%u%s)%s%s%s",
                        fn.name.c_str(), fn.startIp, fn.endIp, fn.argc, fn.hasVarArgs ? "+" : "",
                        fn.ns.empty() ? "" : (" ns:" + fn.ns).c_str(),
                        fn.package.empty() ? "" : (" pkg:" + fn.package).c_str(),
                        hasBody ? "" : " [ext]");
                    // Function bodies can contain byte value 0, which is also
                    // OP_FUNC_DECL. Skip directly to the compiler's exclusive
                    // end address instead of scanning body operands as new
                    // declarations.
                    const size_t nextFunction = hasBody && endAddr > curIp
                        ? (size_t)endAddr : i + 7 + argc;
                    i = nextFunction > i ? nextFunction : i + 1;
                } else {
                    i += 8;
                }
                break;
            }
            default: {
                // Step over the operands: a stray operand equal to the build's
                // FUNC_DECL byte is not a declaration.
                const uint32_t operands = dsoOperandCount(op, opcodes, i);
                i += 1 + (operands == kDSOInvalidOp ? 0 : operands);
                break;
            }
        }
    }

    impl->loaded.push_back(dso);
    dso->filename = name ? name : "";
    Console::instance().printf(LogLevel::Info, "VM: loaded '%s' v%u (%zu funcs)", name ? name : "unknown", dso->version, dso->functions.size());
    return true;
}

bool VirtualMachine::loadScriptFile(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
    return loadScript(data.data(), data.size(), path);
}

const std::vector<DSOFile*>& VirtualMachine::loadedScripts() const {
    return impl->loaded;
}

VMValue VirtualMachine::callFunction(const char* name, const std::vector<VMValue>& args) {
    // Check natives first
    auto nit = impl->natives.find(name);
    if (nit != impl->natives.end()) {
        return nit->second(args);
    }

    // Find in loaded DSOs
    for (auto* dso : impl->loaded) {
        auto fit = dso->funcMap.find(name);
        if (fit != dso->funcMap.end()) {
            if (!fit->second->package.empty() &&
                (!ScriptEngine::instance().ts() ||
                 !ScriptEngine::instance().ts()->isActivePackage(fit->second->package)))
                continue;
            return execute(dso, fit->second->startIp, args);
        }
    }

    return {};
}

bool VirtualMachine::callScriptFunction(const char* name, const std::vector<VMValue>& args,
                                        VMValue& result) {
    for (auto* dso : impl->loaded) {
        auto fit = dso->funcMap.find(name);
        if (fit == dso->funcMap.end()) continue;
        if (!fit->second->package.empty() &&
            (!ScriptEngine::instance().ts() ||
             !ScriptEngine::instance().ts()->isActivePackage(fit->second->package)))
            continue;
        result = execute(dso, fit->second->startIp, args);
        return true;
    }
    return false;
}

VMValue VirtualMachine::callMethod(const char* objName, const char* method, const std::vector<VMValue>& args) {
    // DSO methods receive the target as %this before explicit arguments.
    std::string fullName = std::string(objName) + "::" + method;
    std::vector<VMValue> methodArgs;
    methodArgs.reserve(args.size() + 1);
    methodArgs.emplace_back(objName);
    methodArgs.insert(methodArgs.end(), args.begin(), args.end());
    for (auto* dso : impl->loaded) {
        auto fit = dso->funcMap.find(fullName);
        if (fit != dso->funcMap.end() &&
            (fit->second->package.empty() ||
             (ScriptEngine::instance().ts() &&
              ScriptEngine::instance().ts()->isActivePackage(fit->second->package))))
            return execute(dso, fit->second->startIp, methodArgs, true);
    }
    return {};
}
// An array index is appended to a local's name: %a[0] is %a0.
static std::string dsoArrayKeySuffix(const std::string& varName, const std::string& index) {
    const bool numeric = !index.empty() &&
        std::all_of(index.begin(), index.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!varName.empty() && varName[0] == '%' && numeric) return index;
    return "[" + index + "]";
}


static constexpr uint32_t kTopLevelIp = 0xFFFFFFFFu;

VMValue VirtualMachine::executeTopLevel(DSOFile* dso) {
    return execute(dso, kTopLevelIp, {}, false);
}

VMValue VirtualMachine::execute(DSOFile* dso, uint32_t startIp,
                                const std::vector<VMValue>& args, bool methodCall) {
    const bool topLevel = startIp == kTopLevelIp;
    if (topLevel) startIp = 0;
    VMContext ctx;
    ctx.dso = dso;
    ctx.ip = startIp;
    uint32_t bodyStart = startIp;
    std::string frameFunction;

    // Map passed arguments to local variable names by matching to function declaration
    for (auto& fn : dso->functions) {
        if (!topLevel && fn.startIp == startIp) {
            // For namespaced functions, %this is the method's target object
            // (passed as args[0] from the method dispatch, before script-level args)
            bool isMethod = methodCall && !fn.ns.empty();
            uint32_t argOfs = 0;
            if (isMethod && args.size() > 0) {
                ctx.locals["%this"] = args[0];
                argOfs = 1;
            }
            // TorqueScript exposes the complete call frame through these
            // variables.  Keep DSO functions consistent with the source
            // interpreter, including empty values for omitted parameters.
            ctx.locals["%argc"] = VMValue((int32_t)args.size());
            for (size_t ai = 0; ai < args.size(); ++ai)
                ctx.locals["%argv[" + std::to_string(ai) + "]"] = args[ai];
            for (uint32_t ai = 0; ai < fn.argc && ai + argOfs < (uint32_t)args.size(); ai++) {
                std::string localName = ai < fn.argNames.size() ? fn.argNames[ai] : "";
                if (localName.empty() || (localName[0] != '%' && localName[0] != '$'))
                    localName.insert(localName.begin(), '%');
                ctx.locals[localName] = args[ai + argOfs];
            }
            for (uint32_t ai = 0; ai < fn.argc; ++ai) {
                std::string localName = ai < fn.argNames.size() ? fn.argNames[ai] : "";
                if (localName.empty() || (localName[0] != '%' && localName[0] != '$'))
                    localName.insert(localName.begin(), '%');
                if (!ctx.locals.count(localName)) ctx.locals[localName] = VMValue("");
            }
            bodyStart = fn.startIp + 7 + fn.argc;
            frameFunction = fn.name;
            const uint32_t varArgStart = fn.argc + argOfs;
            if (fn.hasVarArgs && varArgStart < (uint32_t)args.size()) {
                std::string varargStr;
                for (uint32_t ai = varArgStart; ai < (uint32_t)args.size(); ai++) {
                    if (ai > varArgStart) varargStr += "\t";
                    varargStr += args[ai].toString();
                }
                ctx.locals["%__rest__"] = VMValue(varargStr);
            }
            break;
        }
    }

    impl->callStack.push(ctx);
    VMContext* frame = &impl->callStack.top();
    // The debugger's frame and break lines (CodeBlock line break pairs).
    if (dso->breakLineAt.size() != dso->opcodes.size()) {
        dso->breakLineAt.assign(dso->opcodes.size(), 0);
        for (const auto& [line, ip] : dso->lineBreaks)
            if (ip < dso->breakLineAt.size() && !dso->breakLineAt[ip]) dso->breakLineAt[ip] = line;
    }
    const std::string* sourceName = RemoteDebug::compiledFileName(dso);
    const std::string debugFile = sourceName ? *sourceName : dso->filename;
    RemoteDebug::pushFrame(debugFile, frameFunction, &frame->locals);
    struct DebugFrameGuard { ~DebugFrameGuard() { RemoteDebug::popFrame(); } } debugFrameGuard;

    // The slots were decoded and ident-patched once, in loadScript.
    const std::vector<uint32_t>& opcodes = dso->opcodes;

    // Globals live in the interpreter's store so compiled and source scripts share them.
    auto globalGet = [&](const std::string& key) -> VMValue {
        if (auto* tsGlobals = ScriptEngine::instance().ts()) return tsGlobals->getGlobal("$" + key);
        auto it = impl->globals.find(key);
        return it != impl->globals.end() ? it->second : VMValue("");
    };
    auto globalSet = [&](const std::string& key, const VMValue& val) {
        if (auto* tsGlobals = ScriptEngine::instance().ts()) { tsGlobals->setGlobal("$" + key, val); return; }
        impl->globals[key] = val;
        Console::instance().setVariable(key.c_str(), val.toString().c_str());
    };

    auto identifierIndex = [&](size_t slot, uint32_t raw) -> uint32_t {
        const auto it = dso->identTable.find((uint32_t)slot);
        return it == dso->identTable.end() ? raw : it->second;
    };

    // Convert vector to stack interface
    struct ExprStack {
        std::vector<VMValue> v;
        VMValue def;
        void push(const VMValue& x) { v.push_back(x); }
        VMValue pop() { if (v.empty()) return {}; VMValue x = v.back(); v.pop_back(); return x; }
        VMValue& top() { if (v.empty()) { def = {}; return def; } return v.back(); }
        bool empty() const { return v.empty(); }
        size_t size() const { return v.size(); }
    };
    ExprStack stack;
    // Copy existing stack items
    for (auto& item : frame->exprStack) stack.push(item);
    frame->exprStack.clear();

    // Torque string stack on top of the expression stack. The current string is a value
    // produced since the last ADVANCE (the stack grew past that segment's base); otherwise empty.
    auto strCurrent = [&]() -> std::string {
        const size_t base = frame->strBase.empty() ? 0 : frame->strBase.back();
        if (stack.size() > base) { std::string v = stack.top().toString(); stack.pop(); return v; }
        return {};
    };
    auto strAdvance = [&](std::string segment) {
        frame->strSegs.push_back(std::move(segment));
        frame->strBase.push_back(stack.size());
    };
    auto strPopSegment = [&]() -> std::string {
        if (frame->strSegs.empty()) return {};
        std::string v = std::move(frame->strSegs.back());
        frame->strSegs.pop_back();
        frame->strBase.pop_back();
        return v;
    };


    size_t execIp = bodyStart;
    uint32_t safety = 0;
    const uint32_t MAX_OPS = 100000;

    while (execIp < opcodes.size() && safety++ < MAX_OPS) {
        if (const uint32_t line = dso->breakLineAt[execIp]) RemoteDebug::statement(debugFile, (int)line);
        // Translate this build's raw opcode numbering to the canonical enum.
        const uint32_t rawOp = opcodes[execIp];
        uint32_t op = dso->opMap ? dso->opMap->canonical(rawOp) : rawOp;
        if (op == kDSOInvalidOp) {
            Console::instance().printf(LogLevel::Warn, "VM: invalid opcode 0x%02X at IP %zu/%zu", rawOp, execIp, opcodes.size());
            execIp++;
            continue;
        }

        switch (op) {
            // === Control flow ===
            case (uint32_t)DSOOpcode::OP_FUNC_DECL: {
                // Reached in top-level code: step over the declaration and body.
                if (execIp + 6 < opcodes.size()) {
                    const bool hasBody = opcodes[execIp + 4] != 0;
                    const uint32_t endAddr = opcodes[execIp + 5];
                    const uint32_t argc = opcodes[execIp + 6];
                    execIp = hasBody && endAddr > execIp ? endAddr : execIp + 7 + argc;
                } else {
                    execIp = opcodes.size();
                }
                continue;
            }

            case (uint32_t)DSOOpcode::OP_RETURN: {
                VMValue ret;
                if (!stack.empty()) {
                    ret = stack.top();
                }
                impl->callStack.pop();
                return ret;
            }

            case (uint32_t)DSOOpcode::OP_JMP: {
                if (execIp + 1 < opcodes.size())
                    execIp = opcodes[execIp + 1];
                else execIp++;
                continue;
            }

            case (uint32_t)DSOOpcode::OP_JMPIF: {
                if (execIp + 1 < opcodes.size()) {
                    bool cond = false;
                    if (!stack.empty()) { cond = stack.top().toBool(); stack.pop(); }
                    if (cond) execIp = opcodes[execIp + 1];
                    else execIp += 2;  // skip the unused jump target
                } else execIp++;
                continue;
            }

            case (uint32_t)DSOOpcode::OP_JMPIFNOT: {
                if (execIp + 1 < opcodes.size()) {
                    bool cond = false;
                    if (!stack.empty()) { cond = stack.top().toBool(); stack.pop(); }
                    if (!cond) execIp = opcodes[execIp + 1];
                    else execIp += 2;  // skip the unused jump target
                } else execIp++;
                continue;
            }

            case (uint32_t)DSOOpcode::OP_JMPIFF: {
                if (execIp + 1 < opcodes.size()) {
                    double val = 0;
                    if (!stack.empty()) { val = stack.top().toDouble(); stack.pop(); }
                    if (val != 0.0) execIp = opcodes[execIp + 1];
                    else execIp += 2;  // skip the unused jump target
                } else execIp++;
                continue;
            }

            case (uint32_t)DSOOpcode::OP_JMPIFFNOT: {
                if (execIp + 1 < opcodes.size()) {
                    double val = 0;
                    if (!stack.empty()) { val = stack.top().toDouble(); stack.pop(); }
                    if (val == 0.0) execIp = opcodes[execIp + 1];
                    else execIp += 2;  // skip the unused jump target
                } else execIp++;
                continue;
            }

            // === Stack operations ===
            case (uint32_t)DSOOpcode::OP_PUSH: {
                // Pop top of expr stack into current arg frame
                if (!impl->argFrames.empty() && !stack.empty()) {
                    impl->argFrames.back().args.push_back(stack.pop());
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_PUSH_FRAME: {
                // Start a new argument frame
                impl->argFrames.push_back(ArgFrame{});
                break;
            }

            // === Immediate load ===
            case (uint32_t)DSOOpcode::OP_LOADIMMED_UINT: {
                if (execIp + 1 < opcodes.size())
                    stack.push(VMValue((int32_t)opcodes[execIp + 1]));
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_LOADIMMED_FLT: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t idx = opcodes[execIp + 1];
                    // Function bodies index the function tables, top-level code the global ones.
                    // (Builds whose files carry no function tables index the global ones.)
                    const auto& floats = topLevel || dso->functionFloats.empty() ? dso->globalFloats : dso->functionFloats;
                    double val = idx < floats.size() ? floats[idx] : 0;
                    stack.push(VMValue((float)val));
                }
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_LOADIMMED_STR: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t idx = opcodes[execIp + 1];
                    const auto& strs = topLevel || dso->functionStrings.empty() ? dso->globalStrings : dso->functionStrings;
                    const char* s = idx < strs.size() ? &strs[idx] : "";
                    stack.push(VMValue(s));
                }
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_TAG_TO_STR: {
                // A tagged string ('MsgFoo'): the same string tables as LOADIMMED_STR, yielding a net-string tag.
                if (execIp + 1 < opcodes.size()) {
                    const uint32_t idx = opcodes[execIp + 1];
                    const auto& strs = topLevel || dso->functionStrings.empty() ? dso->globalStrings : dso->functionStrings;
                    stack.push(VMValue(NetStrings::literal(idx < strs.size() ? &strs[idx] : "")));
                }
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_LOADIMMED_IDENT: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t idx = identifierIndex(execIp + 1, opcodes[execIp + 1]);
                    const char* s = "";
                    if (idx < dso->globalStrings.size()) s = &dso->globalStrings[idx];
                    stack.push(VMValue(s));
                }
                execIp++;
                break;
            }

            // === Variable operations ===
            case (uint32_t)DSOOpcode::OP_SETCURVAR:
            case (uint32_t)DSOOpcode::OP_SETCURVAR_CREATE: {
                // Clear any stale array key from previous access
                frame->curArrayKey.clear();
                if (execIp + 1 < opcodes.size()) {
                    uint32_t idx = identifierIndex(execIp + 1, opcodes[execIp + 1]);
                    const char* name = "";
                    if (idx < dso->globalStrings.size()) name = &dso->globalStrings[idx];

                    // Handle $ prefix for global, % for local
                    if (name[0] == '$') {
                        frame->curVarName = name + 1;
                    } else if (name[0] == '%') {
                        // Local variable
                        frame->curVarName = std::string("%") + (name + 1);
                    } else {
                        frame->curVarName = name;
                    }
                }
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_LOADVAR_UINT:
            case (uint32_t)DSOOpcode::OP_LOADVAR_FLT:
            case (uint32_t)DSOOpcode::OP_LOADVAR_STR: {
                if (!frame->curVarName.empty()) {
                    std::string varKey = frame->curVarName;
                    // Append array key if set
                    if (!frame->curArrayKey.empty())
                        varKey += dsoArrayKeySuffix(frame->curVarName, frame->curArrayKey);

                    if (frame->curVarName[0] == '%') {
                        auto it = frame->locals.find(varKey);
                        if (it != frame->locals.end())
                            stack.push(it->second);
                        else
                            stack.push(VMValue(""));  // an unset variable is the empty string
                    } else {
                        stack.push(globalGet(varKey));
                    }
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_SAVEVAR_UINT:
            case (uint32_t)DSOOpcode::OP_SAVEVAR_FLT:
            case (uint32_t)DSOOpcode::OP_SAVEVAR_STR: {
                if (!frame->curVarName.empty() && !stack.empty()) {
                    VMValue val = stack.top();  // stays: assignment is an expression
                    std::string varKey = frame->curVarName;
                    if (!frame->curArrayKey.empty())
                        varKey += dsoArrayKeySuffix(frame->curVarName, frame->curArrayKey);

                    if (frame->curVarName[0] == '%') {
                        frame->locals[varKey] = val;
                    } else {
                        globalSet(varKey, val);
                    }
                }
                break;
            }

            // === Arithmetic ===
            case (uint32_t)DSOOpcode::OP_ADD: {
                if (stack.size() >= 2) {
                    VMValue b = stack.top(); stack.pop();
                    VMValue a = stack.top(); stack.pop();
                    // OP_ADD is a float add; OP_ADVANCE_STR concatenates.
                    stack.push(VMValue(a.toDouble() + b.toDouble()));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_SUB: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(b - a));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_MUL: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(a * b));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_DIV: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    if (a != 0) stack.push(VMValue(b / a));
                    else stack.push(VMValue(0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_MOD: {
                if (stack.size() >= 2) {
                    int32_t b = stack.top().toInt(); stack.pop();
                    int32_t a = stack.top().toInt(); stack.pop();
                    if (a != 0) stack.push(VMValue(b % a));
                    else stack.push(VMValue(0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_NEG: {
                if (!stack.empty()) {
                    stack.top() = VMValue(-stack.top().toDouble());
                }
                break;
            }

            // === Comparison ===
            case (uint32_t)DSOOpcode::OP_CMPEQ: {
                if (stack.size() >= 2) {
                    VMValue b = stack.top(); stack.pop();
                    VMValue a = stack.top(); stack.pop();
                    bool eq = (a.toDouble() == b.toDouble()) ||
                              (a.type == VMValue::String && b.type == VMValue::String && a.str == b.str);
                    stack.push(VMValue(eq ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_CMPNE: {
                if (stack.size() >= 2) {
                    VMValue b = stack.top(); stack.pop();
                    VMValue a = stack.top(); stack.pop();
                    bool ne = (a.toDouble() != b.toDouble());
                    if (a.type == VMValue::String && b.type == VMValue::String) ne = (a.str != b.str);
                    stack.push(VMValue(ne ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_CMPGR: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(b > a ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_CMPGE: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(b >= a ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_CMPLT: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(b < a ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_CMPLE: {
                if (stack.size() >= 2) {
                    double b = stack.top().toDouble(); stack.pop();
                    double a = stack.top().toDouble(); stack.pop();
                    stack.push(VMValue(b <= a ? 1 : 0));
                }
                break;
            }

            // === Logical ===
            case (uint32_t)DSOOpcode::OP_NOT: {
                if (!stack.empty()) {
                    stack.top() = VMValue(!stack.top().toBool() ? 1 : 0);
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_NOTF: {
                if (!stack.empty()) {
                    stack.top() = VMValue(!stack.top().toBool() ? 1.0 : 0.0);
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_AND: {
                if (stack.size() >= 2) {
                    bool b = stack.top().toBool(); stack.pop();
                    bool a = stack.top().toBool(); stack.pop();
                    stack.push(VMValue((a && b) ? 1 : 0));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_OR: {
                if (stack.size() >= 2) {
                    bool b = stack.top().toBool(); stack.pop();
                    bool a = stack.top().toBool(); stack.pop();
                    stack.push(VMValue((a || b) ? 1 : 0));
                }
                break;
            }

            // === Call ===
            case (uint32_t)DSOOpcode::OP_CALLFUNC:
            case (uint32_t)DSOOpcode::OP_CALLFUNC_RESOLVE: {
                if (execIp + 3 < opcodes.size()) {
                    uint32_t nameIdx = identifierIndex(execIp + 1, opcodes[execIp + 1]);
                    uint32_t nsIdx = identifierIndex(execIp + 2, opcodes[execIp + 2]);
                    const uint32_t callType = opcodes[execIp + 3];  // 0 function, 1 method, 2 parent

                    const char* name = "";
                    if (nameIdx < dso->globalStrings.size()) name = &dso->globalStrings[nameIdx];

                    // Offset 0 is the no-namespace sentinel (a method call names none).
                    const char* ns = "";
                    if (nsIdx != 0 && nsIdx < dso->globalStrings.size()) ns = &dso->globalStrings[nsIdx];

                    // Collect arguments from current arg frame
                    std::vector<VMValue> callArgs;
                    if (!impl->argFrames.empty()) {
                        callArgs = std::move(impl->argFrames.back().args);
                        impl->argFrames.pop_back();
                    }
                    // obj.method(): resolve along the object's namespaces, as the source interpreter does.
                    if (callType == 1 && !callArgs.empty() && ScriptEngine::instance().ts()) {
                        VMValue methodResult;
                        const std::vector<VMValue> methodRest(callArgs.begin() + 1, callArgs.end());
                        if (ScriptEngine::instance().ts()->callObjectMethod(callArgs[0].toString(), name, methodRest, &methodResult)) {
                            stack.push(methodResult);
                            execIp += 3;
                            break;
                        }
                    }
                    // Build full function name: ns::name
                    std::string fullName;
                    if (ns && ns[0]) fullName = std::string(ns) + "::" + name;
                    else fullName = name;

                    // Check native first (try namespaced, then bare name)
                    // Try native (namespaced first, then bare name fallback)
                    auto findNative = [&](const std::string& fn) -> bool {
                        auto low = fn;
                        for (auto& c : low) c = (char)tolower((unsigned char)c);
                        // A console method has no global function of its name.
                        if (RetailCommands::isMethodOnly(low)) return false;
                        auto nit = impl->natives.find(low);
                        if (nit != impl->natives.end()) { stack.push(nit->second(callArgs)); return true; }
                        return false;
                    };
                    auto findDSO = [&](const std::string& fn, bool methodCall) -> bool {
                        for (auto* ds : impl->loaded) {
                            auto fit = ds->funcMap.find(fn);
                            if (fit != ds->funcMap.end()) {
                                if (!fit->second->package.empty() &&
                                    (!ScriptEngine::instance().ts() ||
                                     !ScriptEngine::instance().ts()->isActivePackage(fit->second->package)))
                                    continue;
                                stack.push(execute(ds, fit->second->startIp, callArgs, methodCall));
                                return true;
                            }
                        }
                        return false;
                    };
                    // A script definition replaces the engine function of
                    // the same name (Namespace::addFunction), so script
                    // functions resolve before natives.
                    const bool methodCall = op == (uint32_t)DSOOpcode::OP_CALLFUNC;
                    if (!findDSO(fullName, methodCall) && !findNative(fullName)) {
                        // bare name fallback (e.g. "someField" from "SomeCtrl::someField")
                        if (!findDSO(name, methodCall) && !findNative(name)) {
                            Console::instance().printf(LogLevel::Debug, "VM: calling unknown func %s", fullName.c_str());
                            stack.push(VMValue(0));
                        }
                    }

                    execIp += 3;
                }
                break;
            }

            // === Type conversion ===
            case (uint32_t)DSOOpcode::OP_STR_TO_UINT: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toInt()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_STR_TO_FLT: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toFloat()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_STR_TO_NONE: {
                // Torque leaves the string stack alone here: a function falling off its end returns
                // the last string produced (the demo's pickPlayerSpawn ends in a bare call).
                break;
            }
            case (uint32_t)DSOOpcode::OP_FLT_TO_UINT: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toInt()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_FLT_TO_STR: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toString()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_FLT_TO_NONE: {
                if (!stack.empty()) stack.pop();
                break;
            }
            case (uint32_t)DSOOpcode::OP_UINT_TO_FLT: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toFloat()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_UINT_TO_STR: {
                if (!stack.empty()) { stack.top() = VMValue(stack.top().toString()); }
                break;
            }
            case (uint32_t)DSOOpcode::OP_UINT_TO_NONE: {
                if (!stack.empty()) stack.pop();
                break;
            }

            // === Bitwise ===
            case (uint32_t)DSOOpcode::OP_BITAND: {
                if (stack.size() >= 2) {
                    int32_t b = stack.top().toInt(); stack.pop();
                    int32_t a = stack.top().toInt(); stack.pop();
                    stack.push(VMValue(a & b));
                }
                break;
            }
            case (uint32_t)DSOOpcode::OP_BITOR: {
                if (stack.size() >= 2) {
                    int32_t b = stack.top().toInt(); stack.pop();
                    int32_t a = stack.top().toInt(); stack.pop();
                    stack.push(VMValue(a | b));
                }
                break;
            }
            case (uint32_t)DSOOpcode::OP_XOR: {
                if (stack.size() >= 2) {
                    int32_t b = stack.top().toInt(); stack.pop();
                    int32_t a = stack.top().toInt(); stack.pop();
                    stack.push(VMValue(a ^ b));
                }
                break;
            }

            // === String ===
            case (uint32_t)DSOOpcode::OP_COMPARE_STR: {
                // $= : the last finished segment (NUL-terminated) against the current string, ignoring case.
                std::string b = strCurrent();
                std::string a = strPopSegment();
                if (const size_t nul = a.find('\0'); nul != std::string::npos) a.resize(nul);
                stack.push(VMValue(strcasecmp(a.c_str(), b.c_str()) == 0 ? 1 : 0));
                break;
            }

            case (uint32_t)DSOOpcode::OP_ADVANCE_STR: {
                // Finish the current segment; the next string is appended after it.
                strAdvance(strCurrent());
                break;
            }

            case (uint32_t)DSOOpcode::OP_REWIND_STR:
            case (uint32_t)DSOOpcode::OP_TERMINATE_REWIND_STR: {
                // Join the last finished segment with the current one (C-string semantics).
                std::string current = strCurrent();
                current = strPopSegment() + current;
                if (const size_t nul = current.find('\0'); nul != std::string::npos) current.resize(nul);
                stack.push(VMValue(current));
                break;
            }

            // === Object operations ===
            case (uint32_t)DSOOpcode::OP_CREATE_OBJECT: {
                // PUSH_FRAME, className, name, ctor args... then CREATE_OBJECT(parent, isDatablock, failJump).
                if (execIp + 3 < opcodes.size()) {
                    const uint32_t parentIdx = identifierIndex(execIp + 1, opcodes[execIp + 1]);
                    const bool isDatablock = opcodes[execIp + 2] != 0;
                    const uint32_t failJump = opcodes[execIp + 3];
                    // Offset 0 is the no-parent sentinel (as for FUNC_DECL's namespace/package).
                    const char* parent = parentIdx != 0 && parentIdx < dso->globalStrings.size()
                        ? &dso->globalStrings[parentIdx] : "";

                    std::vector<VMValue> objectArgs;
                    if (!impl->argFrames.empty()) {
                        objectArgs = std::move(impl->argFrames.back().args);
                        impl->argFrames.pop_back();
                    }
                    auto* obj = new ScriptObject;
                    if (!objectArgs.empty()) obj->className = objectArgs[0].toString();
                    if (objectArgs.size() > 1) obj->name = objectArgs[1].toString();
                    bool failed = obj->className.empty();
                    // `: parent` copies the parent's fields into the new object.
                    if (!failed && *parent) {
                        auto& scriptEngine = ScriptEngine::instance();
                        ScriptObject* source = isDatablock ? scriptEngine.findDataBlock(parent) : nullptr;
                        if (!source) source = scriptEngine.findObject(parent);
                        if (source) obj->fields = source->fields;
                        else {
                            Console::instance().printf(LogLevel::Error, "Unable to find parent object %s for %s.",
                                                       parent, obj->className.c_str());
                            failed = true;
                        }
                    }
                    if (failed) {
                        delete obj;
                        frame->curNewObject = nullptr;
                        // Skip the body; the jump lands at the matching END_OBJECT.
                        execIp = failJump;
                        continue;
                    }
                    if (!isDatablock && ScriptEngine::instance().ts()) ScriptEngine::instance().ts()->nameNewObject(obj);
                    frame->curNewObject = obj;
                    frame->curNewIsDatablock = isDatablock;
                    execIp += 3;
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_ADD_OBJECT: {
                // The object's fields are set; register it, under the enclosing
                // object unless it is a root declaration.
                const bool placeAtRoot = execIp + 1 < opcodes.size() && opcodes[execIp + 1] != 0;
                auto* tsObjects = ScriptEngine::instance().ts();
                if (frame->curNewObject && tsObjects) {
                    ScriptObject* enclosing = placeAtRoot || frame->createStack.empty()
                        ? nullptr : frame->createStack.back().obj;
                    ScriptObject* obj = frame->curNewObject;
                    const bool datablock = frame->curNewIsDatablock;
                    VMContext::NewObject entry{obj, datablock, VMValue(0)};
                    entry.id = datablock ? tsObjects->registerNewDatablock(obj)
                                         : tsObjects->registerNewObject(obj, enclosing);
                    // A redeclared datablock is merged into the existing one and freed.
                    if (datablock) entry.obj = ScriptEngine::instance().findDataBlock(obj->name.c_str());
                    frame->createStack.push_back(entry);
                    frame->curNewObject = nullptr;
                }
                execIp += 1;  // placeAtRoot flag
                break;
            }

            case (uint32_t)DSOOpcode::OP_END_OBJECT: {
                const bool placeAtRoot = execIp + 1 < opcodes.size() && opcodes[execIp + 1] != 0;
                VMValue id(0);
                if (!frame->createStack.empty()) {
                    id = frame->createStack.back().id;
                    frame->createStack.pop_back();
                }
                // A root `new` is an expression yielding the object's id.
                if (placeAtRoot) stack.push(id);
                execIp += 1;  // placeAtRoot flag
                break;
            }

            case (uint32_t)DSOOpcode::OP_SETCUROBJECT: {
                // Pop object name from stack
                if (!stack.empty()) {
                    std::string name = stack.top().toString();
                    stack.pop();
                    frame->curObject = ScriptEngine::instance().findObject(name.c_str());
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_SETCUROBJECT_NEW:
                frame->curObject = frame->curNewObject;
                break;

            case (uint32_t)DSOOpcode::OP_SETCURFIELD: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t idx = identifierIndex(execIp + 1, opcodes[execIp + 1]);
                    const char* field = "";
                    if (idx < dso->globalStrings.size()) field = &dso->globalStrings[idx];
                    frame->curFieldName = field;
                }
                execIp++;
                break;
            }

            case (uint32_t)DSOOpcode::OP_SAVEFIELD_UINT:
            case (uint32_t)DSOOpcode::OP_SAVEFIELD_FLT:
            case (uint32_t)DSOOpcode::OP_SAVEFIELD_STR: {
                // Assignment is an expression: the value stays for the *_TO_NONE that follows.
                if (frame->curObject && !stack.empty())
                    ScriptEngine::instance().setObjectField(frame->curObject, frame->curFieldName, stack.top());
                break;
            }

            case (uint32_t)DSOOpcode::OP_LOADFIELD_UINT:
            case (uint32_t)DSOOpcode::OP_LOADFIELD_FLT:
            case (uint32_t)DSOOpcode::OP_LOADFIELD_STR: {
                if (frame->curObject) {
                    if (const auto* value = findObjectField(frame->curObject, frame->curFieldName))
                        stack.push(*value);
                    else if (const GuiControl* control = frame->curObject->name.empty() ? nullptr
                                 : Engine::instance().guiRenderer().findControl(frame->curObject->name);
                             control && control->fields.count(frame->curFieldName))
                        // State the renderer keeps on a control (an AVI's `done`).
                        stack.push(VMValue(control->fields.at(frame->curFieldName)));
                    else stack.push(VMValue(""));  // an unset field is the empty string
                }
                break;
            }

            // ── Control flow (no-pop variants) ──
            case (uint32_t)DSOOpcode::OP_JMPIF_NP: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t target = opcodes[execIp + 1];
                    if (stack.top().toBool())
                        execIp = target;
                    else {
                        stack.pop();  // fall-through discards the tested value
                        execIp += 2;
                    }
                } else execIp++;
                continue;
            }

            case (uint32_t)DSOOpcode::OP_JMPIFNOT_NP: {
                if (execIp + 1 < opcodes.size()) {
                    uint32_t target = opcodes[execIp + 1];
                    if (!stack.top().toBool())
                        execIp = target;
                    else {
                        stack.pop();  // fall-through discards the tested value
                        execIp += 2;
                    }
                } else execIp++;
                continue;
            }

            // ── Bitwise shift and complement ──
            case (uint32_t)DSOOpcode::OP_SHR: {
                if (stack.size() >= 2) {
                    uint32_t b = (uint32_t)stack.top().toInt(); stack.pop();
                    uint32_t a = (uint32_t)stack.top().toInt(); stack.pop();
                    stack.push(VMValue((int32_t)(a >> b)));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_SHL: {
                if (stack.size() >= 2) {
                    uint32_t b = (uint32_t)stack.top().toInt(); stack.pop();
                    uint32_t a = (uint32_t)stack.top().toInt(); stack.pop();
                    stack.push(VMValue((int32_t)(a << b)));
                }
                break;
            }

            case (uint32_t)DSOOpcode::OP_ONESCOMPLEMENT: {
                if (!stack.empty())
                    stack.top() = VMValue(~stack.top().toInt());
                break;
            }

            // ── Array variable access ──
            case (uint32_t)DSOOpcode::OP_SETCURVAR_ARRAY:
            case (uint32_t)DSOOpcode::OP_SETCURVAR_ARRAY_CREATE: {
                // The element's variable is the array name joined with its index
                // ($a[1,2] is $a1_2); there is no operand.
                std::string full;
                if (!stack.empty()) { full = stack.top().toString(); stack.pop(); }
                frame->curArrayKey.clear();
                if (!full.empty() && full[0] == '$') frame->curVarName = full.substr(1);
                else frame->curVarName = full;
                break;
            }

            // ── Internal object ──
            case (uint32_t)DSOOpcode::OP_SETCUROBJECT_INTERNAL: {
                // Treat like SETCUROBJECT but for internal fields
                if (!stack.empty()) {
                    std::string name = stack.top().toString();
                    stack.pop();
                    frame->curObject = ScriptEngine::instance().findObject(name.c_str());
                }
                break;
            }

            // ── Array field access ──
            case (uint32_t)DSOOpcode::OP_SETCURFIELD_ARRAY: {
                if (!stack.empty()) {
                    std::string idx = stack.top().toString();
                    stack.pop();
                    frame->curFieldName = frame->curFieldName + "[" + idx + "]";
                }
                break;
            }

            // ── String builder append ops ──
            case (uint32_t)DSOOpcode::OP_ADVANCE_STR_APPENDCHAR:
            case (uint32_t)DSOOpcode::OP_ADVANCE_STR_COMMA:
            case (uint32_t)DSOOpcode::OP_ADVANCE_STR_NUL: {
                // Append a character to the current string and finish the segment.
                // The character is an operand for APPENDCHAR; array indices join with '_'.
                char ch = '_';
                if (op == (uint32_t)DSOOpcode::OP_ADVANCE_STR_APPENDCHAR) {
                    ch = execIp + 1 < opcodes.size() ? (char)opcodes[execIp + 1] : '\0';
                    execIp += 1;
                } else if (op == (uint32_t)DSOOpcode::OP_ADVANCE_STR_NUL) ch = '\0';
                std::string current = strCurrent();
                current.push_back(ch);
                strAdvance(std::move(current));
                break;
            }

            // ── Unit conversion ──
            case (uint32_t)DSOOpcode::OP_UNIT_CONVERSION: {
                // Stub: consumes args from stack, pushes result
                // Units in T2: feet/inches etc. - treat as no-op identity
                if (execIp + 2 < opcodes.size()) {
                    uint32_t type = opcodes[execIp + 1];
                    (void)type;
                    uint32_t numArgs = opcodes[execIp + 2];
                    if (numArgs > 0 && !stack.empty()) {
                        VMValue val = stack.top(); stack.pop();
                        stack.push(val);
                    }
                    execIp += 2;
                }
                break;
            }

            // ── Breakpoint ──
            case (uint32_t)DSOOpcode::OP_BREAK:
                Console::instance().printf(LogLevel::Debug, "VM: breakpoint at IP %zu", execIp);
                break;

            default:
                if (op != (uint32_t)DSOOpcode::OP_FUNC_DECL &&
                    op != (uint32_t)DSOOpcode::OP_UNUSED1 &&
                    op != (uint32_t)DSOOpcode::OP_UNUSED2 &&
                    op != (uint32_t)DSOOpcode::OP_UNUSED3) {
                    Console::instance().printf(LogLevel::Warn, "VM: unhandled opcode 0x%02X at IP %zu/%zu", op, execIp, opcodes.size());
                }
                break;
        }
        execIp++;
    }

    if (safety >= MAX_OPS) {
        Console::instance().printf(LogLevel::Warn, "VM: safety limit reached at IP %zu", execIp);
    }

    impl->callStack.pop();
    return {};
}

// === ScriptEngine ===
ScriptEngine* ScriptEngine::instance_ = nullptr;

ScriptEngine::ScriptEngine() : con(&Console::instance()) {
    instance_ = this;
}

ScriptEngine::~ScriptEngine() {
    if (vmInstance || tsInstance || !objects.empty()) shutdown();
    instance_ = nullptr;
}

// GameBase::scriptOnAdd/OnNewDataBlock/OnRemove: server GameBase objects
// report to their datablock's namespace (%data.onAdd(%obj)); which leaf
// classes call which comes from the engine's game/*.cc.
static bool callsScriptOnAdd(const std::string& cls) {
    for (const char* base : {"StaticShape", "Player", "Item", "FlyingVehicle", "HoverVehicle",
                             "WheeledVehicle", "ForceFieldBare"})
        if (EngineClasses::isA(cls, base)) return true;
    return false;
}
static bool callsScriptOnNewDataBlock(const std::string& cls) {
    if (callsScriptOnAdd(cls)) return true;
    for (const char* base : {"Projectile", "Debris", "Explosion", "FireballAtmosphere", "Lightning",
                             "MissionMarker", "ParticleEmissionDummy", "ParticleEmitter", "Precipitation",
                             "Shockwave", "Splash", "StationFXPersonal", "StationFXVehicle", "Trigger",
                             "Turret"})
        if (EngineClasses::isA(cls, base)) return true;
    return false;
}

std::string ScriptEngine::objectDataBlock(ScriptObject* object) {
    if (!object) return {};
    for (const auto& [field, value] : object->fields)
        if (strcasecmp(field.c_str(), "dataBlock") == 0) {
            // TypeGameBaseDataPtr: the field names a datablock (an object
            // sharing its name, such as an Item "Nexus" of ItemData Nexus,
            // is not one).
            const std::string ref = value.toString();
            int id = 0;
            ScriptObject* block = parseObjectId(ref, id) ? findObject(ref.c_str()) : findDataBlock(ref);
            return block ? std::to_string(objectId(block)) : std::string();
        }
    return {};
}

void ScriptEngine::objectAdded(ScriptObject* object) {
    if (!object || object->internals["__added"].toBool()) return;
    object->internals["__added"] = VMValue(1);
    if (EngineClasses::isA(object->className, "SimDataBlock")) registerDataBlock(object);
    EngineObjects::attach(object);
    if (tsInstance) {
        // %this is the object's id, named or not; onAdd resolves through the
        // object's namespace chain. GUI controls get their named onAdd from
        // the GUI renderer once they sit in their parent (callOnAddOnce), so
        // only their class callback runs here.
        const std::string& cls = object->className;
        if (EngineClasses::isA(cls, "GameBase")) {
            const std::string block = objectDataBlock(object);
            const VMValue self(objectId(object));
            if (!block.empty() && callsScriptOnNewDataBlock(cls))
                tsInstance->callObjectMethod(block, "onNewDataBlock", {self});
            if (!block.empty() && callsScriptOnAdd(cls))
                tsInstance->callObjectMethod(block, "onAdd", {self});
            if (auto* game = dynamic_cast<GameBase*>(object->engine.get())) game->onAdded();
            return;
        }
        const bool guiControl = cls.rfind("Gui", 0) == 0 || cls.rfind("Shell", 0) == 0 ||
                                cls.rfind("Hud", 0) == 0 || cls == "GameTSCtrl" ||
                                cls == "VirtualScrollCtrl" || cls == "VirtualScrollContentCtrl";
        const std::vector<std::string> spaces = guiControl ? std::vector<std::string>{cls}
                                                           : objectNamespaces(object);
        for (const std::string& space : spaces) {
            const std::string callback = space + "::onAdd";
            if (!tsInstance->hasFunction(callback)) continue;
            tsInstance->callFunction(callback, {VMValue(objectId(object))});
            break;
        }
    }
}

bool ScriptEngine::setObjectField(ScriptObject* object, const std::string& field,
                                  const VMValue& value) {
    if (!object || field.empty()) return false;
    auto it = object->fields.find(field);
    const VMValue old = it == object->fields.end() ? VMValue() : it->second;
    if (it == object->fields.end()) object->fields[field] = value;
    else it->second = value;
    if (!sameObjectValue(old, value) && tsInstance) {
        const std::string callback = object->className + "::onFieldModified";
        if (tsInstance->hasFunction(callback))
            tsInstance->callFunction(callback, {VMValue(object->name), VMValue(field), old, value});
    }
    return true;
}

bool ScriptEngine::addDeleteNotify(ScriptObject* listener, ScriptObject* target) {
    if (!listener || !target || listener == target) return false;
    const std::string key = objectKey(listener);
    if (std::find(target->deleteNotifyListeners.begin(), target->deleteNotifyListeners.end(), key) ==
        target->deleteNotifyListeners.end())
        target->deleteNotifyListeners.push_back(key);
    return true;
}

bool ScriptEngine::clearDeleteNotify(ScriptObject* listener, ScriptObject* target) {
    if (!listener || !target) return false;
    auto& listeners = target->deleteNotifyListeners;
    const auto oldSize = listeners.size();
    listeners.erase(std::remove(listeners.begin(), listeners.end(), objectKey(listener)), listeners.end());
    return oldSize != listeners.size();
}

// Drop `childKey` from a SimGroup's member list; false if it was not a member.
static bool removeSimGroupChild(ScriptObject* group, const std::string& childKey) {
    const int count = group->internals["__childCount"].toInt();
    for (int i = 0; i < count; ++i) {
        if (group->internals["__child" + std::to_string(i)].toString() != childKey) continue;
        for (int j = i + 1; j < count; ++j)
            group->internals["__child" + std::to_string(j - 1)] =
                group->internals["__child" + std::to_string(j)];
        group->internals.erase("__child" + std::to_string(count - 1));
        group->internals["__childCount"] = VMValue(count - 1);
        return true;
    }
    return false;
}

// SimSet::addObject / SimGroup::addObject. A set lists members (__childN)
// and each member records the sets it is in (__sets); an object is in one
// SimGroup at a time (__parent), so adding it to a group moves it.
bool ScriptEngine::isSimSet(ScriptObject* object) {
    return object && EngineClasses::isA(object->className, "SimSet");
}
bool ScriptEngine::isSimGroup(ScriptObject* object) {
    return object && EngineClasses::isA(object->className, "SimGroup");
}
static bool setHasMember(ScriptObject* set, const std::string& key) {
    const int count = set->internals["__childCount"].toInt();
    for (int i = 0; i < count; ++i)
        if (set->internals["__child" + std::to_string(i)].toString() == key) return true;
    return false;
}
static std::vector<std::string> memberSets(ScriptObject* object) {
    std::vector<std::string> sets;
    auto it = object->internals.find("__sets");
    if (it == object->internals.end()) return sets;
    std::string list = it->second.toString(), item;
    for (char c : list) {
        if (c == '\t') { if (!item.empty()) sets.push_back(item); item.clear(); }
        else item += c;
    }
    if (!item.empty()) sets.push_back(item);
    return sets;
}
static void storeMemberSets(ScriptObject* object, const std::vector<std::string>& sets) {
    std::string list;
    for (const auto& set : sets) list += (list.empty() ? "" : "\t") + set;
    if (list.empty()) object->internals.erase("__sets");
    else object->internals["__sets"] = VMValue(list);
}

bool ScriptEngine::addToSet(ScriptObject* set, ScriptObject* object) {
    if (!isSimSet(set) || !object || set == object) return false;
    const std::string key = objectKey(object);
    const std::string setKey = objectKey(set);
    if (isSimGroup(set)) {
        if (auto it = object->internals.find("__parent"); it != object->internals.end()) {
            if (it->second.toString() == setKey) return true;
            if (auto* old = findObject(it->second.toString().c_str())) {
                removeSimGroupChild(old, key);
                PathManager::membershipChanged(old, object);
            }
        }
        object->internals["__parent"] = VMValue(setKey);
        // A GuiControl's parent is its group: the declared link moves too.
        if (auto link = object->internals.find("parent"); link != object->internals.end())
            link->second = VMValue(setKey);
    } else {
        if (setHasMember(set, key)) return true;
        auto sets = memberSets(object);
        sets.push_back(setKey);
        storeMemberSets(object, sets);
    }
    const int count = set->internals["__childCount"].toInt();
    set->internals["__child" + std::to_string(count)] = VMValue(key);
    set->internals["__childCount"] = VMValue(count + 1);
    ++objectTreeRevision;
    PathManager::membershipChanged(set, object);
    return true;
}

bool ScriptEngine::removeFromSet(ScriptObject* set, ScriptObject* object) {
    if (!set || !object) return false;
    const std::string key = objectKey(object);
    const std::string setKey = objectKey(set);
    if (!removeSimGroupChild(set, key)) return false;
    if (auto it = object->internals.find("__parent"); it != object->internals.end() && it->second.toString() == setKey)
        object->internals.erase(it);
    if (auto link = object->internals.find("parent"); link != object->internals.end() && link->second.toString() == setKey)
        object->internals.erase(link);
    auto sets = memberSets(object);
    sets.erase(std::remove(sets.begin(), sets.end(), setKey), sets.end());
    storeMemberSets(object, sets);
    ++objectTreeRevision;
    PathManager::membershipChanged(set, object);
    return true;
}

bool ScriptEngine::deleteScriptObject(const std::string& name) {
    ScriptObject* object = findObject(name.c_str());
    if (!object) return false;
    const std::string objectName = objectKey(object);
    const std::string objectHandle = std::to_string(objectId(object));
    auto it = objects.find(objectName);
    if (it == objects.end() || it->second != object) return false;
    if (object->internals["__deleting"].toBool()) return false;
    object->internals["__deleting"] = VMValue(1);

    std::vector<std::string> children;
    for (const auto& [childName, child] : objects) {
        if (!child) continue;
        const auto parent = child->internals.find("parent");
        if (parent != child->internals.end() && findObject(parent->second.toString().c_str()) == object)
            children.push_back(childName);
    }
    // SimGroup::onRemove deletes the group's members too; a SimSet only
    // lets go of them.
    const int memberCount = object->internals["__childCount"].toInt();
    if (isSimGroup(object) || !isSimSet(object))
        for (int i = 0; i < memberCount; ++i)
            children.push_back(object->internals["__child" + std::to_string(i)].toString());
    else
        for (int i = 0; i < memberCount; ++i)
            if (auto* member = findObject(object->internals["__child" + std::to_string(i)].toString().c_str())) {
                auto sets = memberSets(member);
                sets.erase(std::remove(sets.begin(), sets.end(), objectName), sets.end());
                storeMemberSets(member, sets);
            }
    std::sort(children.begin(), children.end());
    children.erase(std::unique(children.begin(), children.end()), children.end());
    for (const auto& child : children) deleteScriptObject(child);

    if (tsInstance) {
        // Events may have been scheduled on the name or on the id.
        tsInstance->cancelEventsForObject(objectName);
        if (objectHandle != objectName) tsInstance->cancelEventsForObject(objectHandle);
        if (EngineClasses::isA(object->className, "GameBase")) {
            const std::string block = objectDataBlock(object);
            if (!block.empty() && callsScriptOnAdd(object->className))
                tsInstance->callObjectMethod(block, "onRemove", {VMValue(object->id)});
        } else if (!EngineClasses::isA(object->className, "SimDataBlock")) {
            // A datablock's removal runs no script callback; its namespace
            // chain would otherwise reach GameBaseData::onRemove(%data, "").
            for (const std::string& space : objectNamespaces(object)) {
                const std::string callback = space + "::onRemove";
                if (!tsInstance->hasFunction(callback)) continue;
                tsInstance->callFunction(callback, {VMValue(object->id)});
                break;
            }
        }
    }
    const std::string fileObjectKey=lowerName(object->name.empty()?std::to_string(object->id):object->name);
    auto file=s_fileObjectStates.find(fileObjectKey);
    if (file!=s_fileObjectStates.end()) {
        if (file->second.output.is_open()) file->second.output.close();
        s_fileObjectStates.erase(file);
    }
    const std::string tcpKey=lowerName(object->name.empty()?std::to_string(object->id):object->name);
    auto tcp=s_tcpObjectStates.find(tcpKey);
    if (tcp!=s_tcpObjectStates.end()) {
        if (tcp->second.socket>=0) torch_close_socket(tcp->second.socket);
        if (tcp->second.listener>=0) torch_close_socket(tcp->second.listener);
        s_tcpObjectStates.erase(tcp);
    }
    s_httpObjectRequests.erase(tcpKey);
    if (object->engine) object->engine->onRemove();
    const auto listeners = object->deleteNotifyListeners;
    for (const auto& listenerName : listeners) {
        ScriptObject* listener = findObject(listenerName.c_str());
        if (listener && listener->engine) {
            auto state = listener->engine;
            state->onDeleteNotify(object);
            // The native notification may delete its listener through script.
            listener = findObject(listenerName.c_str());
        }
        if (listener && tsInstance) {
            const std::string callback = listener->className + "::onDeleteNotify";
            if (tsInstance->hasFunction(callback))
                tsInstance->callFunction(callback, {VMValue(listenerName), VMValue(object->id)});
        }
    }
    for (auto& [remainingName, remaining] : objects) {
        if (!remaining || remaining == object) continue;
        auto& notifications = remaining->deleteNotifyListeners;
        notifications.erase(std::remove(notifications.begin(), notifications.end(), objectName),
                            notifications.end());
    }
    // SimObject::unregisterObject leaves its group and every set.
    if (auto parent = object->internals.find("__parent"); parent != object->internals.end())
        if (auto* group = findObject(parent->second.toString().c_str())) {
            removeSimGroupChild(group, objectName);
            PathManager::membershipChanged(group, object);
        }
    for (const auto& setKey : memberSets(object))
        if (auto* set = findObject(setKey.c_str())) removeSimGroupChild(set, objectName);
    removeObject(object);
    delete object;
    return true;
}

ScriptEngine& ScriptEngine::instance() {
    return *instance_;
}

bool ScriptEngine::exists() { return instance_ != nullptr; }

static bool s_clientPrefsExportAllowed = false;
void allowClientPrefsExport(bool allowed) { s_clientPrefsExportAllowed = allowed; }
bool clientPrefsExportAllowed() { return s_clientPrefsExportAllowed; }

// Video::setScreenMode: the mode in use is recorded in the prefs the video
// options read back ($pref::Video::resolution "w h bpp" always the mode in
// use, $pref::Video::windowedRes "w h" the windowed size).
static bool applyScreenMode(int width, int height, int bpp, bool fullScreen) {
    auto& platform = Engine::instance().platform();
    auto& config = Engine::instance().renderer().config();
    if (width > 0 && height > 0) {
        config.width = width;
        config.height = height;
        config.fullscreen = fullScreen;
        if (!platform.setVideoMode(width, height, fullScreen, config.vsync)) return false;
    }
    const std::string size = std::to_string(platform.width()) + " " + std::to_string(platform.height());
    if (TorqueScript* ts = ScriptEngine::instance().ts()) {
        ts->setGlobal("$pref::Video::fullScreen", VMValue(fullScreen ? 1 : 0));
        // The options dialog reads $pref::Video::resolution as the mode in
        // use, windowed or not.
        ts->setGlobal("$pref::Video::resolution",
                      VMValue(size + " " + std::to_string(bpp > 0 ? bpp : 32)));
        if (!fullScreen) ts->setGlobal("$pref::Video::windowedRes", VMValue(size));
    }
    return true;
}

bool ScriptEngine::init() {
    if (vmInstance || tsInstance || !objects.empty()) shutdown();
    vmInstance = new VirtualMachine(this);
    tsInstance = new TorqueScript;
    // Retail initializes this engine-backed global before any scripts run.
    // An unset value coerces to false and sends a new live client into chase view.
    tsInstance->setGlobal("$firstPerson", VMValue(1));
    // Audio::AudioTypes: the channel ids alxSetChannelVolume takes. Without
    // these the options volume sliders all land on the default channel.
    // Retail Linux: OptionsDlg/clientDefaults list GSM only for voice.
    tsInstance->setGlobal("$platform", VMValue("linux"));
    tsInstance->setGlobal("$DefaultAudioType", VMValue(AudioSystem::DefaultAudioType));
    tsInstance->setGlobal("$ChatAudioType", VMValue(AudioSystem::ChatAudioType));
    tsInstance->setGlobal("$RadioAudioType", VMValue(AudioSystem::ChatAudioType));
    tsInstance->setGlobal("$GuiAudioType", VMValue(AudioSystem::GuiAudioType));
    tsInstance->setGlobal("$EffectAudioType", VMValue(AudioSystem::EffectAudioType));
    tsInstance->setGlobal("$VoiceAudioType", VMValue(AudioSystem::VoiceAudioType));
    tsInstance->setGlobal("$MusicAudioType", VMValue(AudioSystem::MusicAudioType));

    // Register native functions in TorqueScript interpreter
    tsInstance->registerNative("echo", [](const auto& args) -> VMValue {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        Console::instance().printf(LogLevel::Info, "%s", msg.c_str());
        return VMValue();
    });

    tsInstance->registerNative("warn", [](const auto& args) -> VMValue {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        auto* ts = Engine::instance().script().ts();
        const std::string function = ts ? ts->currentFunction() : std::string();
        const std::string file = ts && !ts->dbgFile().empty() ? ts->dbgFile() : "<runtime>";
        const std::string where = "TS:" + file +
            (function.empty() ? ":" + std::to_string(ts ? ts->dbgLine() : 0)
                              : " [" + function + "]");
        Console::instance().printf(LogLevel::Warn, "%s: %s", where.c_str(), msg.c_str());
        return VMValue();
    });

    tsInstance->registerNative("error", [](const auto& args) -> VMValue {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        auto* ts = Engine::instance().script().ts();
        const std::string function = ts ? ts->currentFunction() : std::string();
        const std::string file = ts && !ts->dbgFile().empty() ? ts->dbgFile() : "<runtime>";
        const std::string where = "TS:" + file +
            (function.empty() ? ":" + std::to_string(ts ? ts->dbgLine() : 0)
                              : " [" + function + "]");
        Console::instance().printf(LogLevel::Error, "%s: %s", where.c_str(), msg.c_str());
        return VMValue();
    });

    tsInstance->registerNative("setFogDistance", setScriptFogDistance);
    tsInstance->registerNative("setFogDensity", setScriptFogDensity);
    tsInstance->registerNative("setFogColor", setScriptFogColor);
    tsInstance->registerNative("setFogTransition", setScriptFogTransition);
    tsInstance->registerNative("setSkyColor", setScriptSkyColor);
    tsInstance->registerNative("setSkyMaterial", setScriptSkyMaterialList);
    tsInstance->registerNative("setSkyMaterialList", setScriptSkyMaterialList);
    // torchRefreshSky(useSkyTextures): reload the live sky from the current material list.
    tsInstance->registerNative("torchRefreshSky", [](const auto& args) -> VMValue {
        if (!Engine::instance().hasGame()) return VMValue(0);
        const bool use = args.empty() || args[0].toInt() != 0;
        return VMValue(Engine::instance().game().world().refreshSky(use) ? 1 : 0);
    });
    tsInstance->registerNative("setSunDirection", setScriptSunDirection);
    tsInstance->registerNative("setSunColor", setScriptSunColor);
    tsInstance->registerNative("setSunAmbient", setScriptSunAmbient);
    tsInstance->registerNative("setPrecipitation", setScriptPrecipitation);
    tsInstance->registerNative("setPrecipitationEnabled", setScriptPrecipitationEnabled);
    tsInstance->registerNative("setPrecipitationType", setScriptPrecipitationType);
    tsInstance->registerNative("setPrecipitationWind", setScriptPrecipitationWind);
    tsInstance->registerNative("setPrecipitationBox", setScriptPrecipitationBox);
    tsInstance->registerNative("setLightning", setScriptLightning);
    tsInstance->registerNative("strikeLightning", strikeScriptLightning);
    tsInstance->registerNative("Lightning::strike", strikeScriptLightning);
    tsInstance->registerNative("MissionCleanup", [](const auto&) -> VMValue {
        clearScriptMissionState();
        Engine::instance().game().world().cleanupMission();
        return VMValue(1);
    });
    auto setMissionObjectEnabled = [](const auto& args, bool enabled) -> VMValue {
        if (args.empty() || args[0].toString().empty()) return VMValue(0);
        return VMValue(Engine::instance().game().world().setMissionObjectEnabled(
            args[0].toString(), enabled) ? 1 : 0);
    };
    auto setMissionObjectHidden = [](const auto& args) -> VMValue {
        if (args.size() < 2 || args[0].toString().empty()) return VMValue(0);
        return VMValue(Engine::instance().game().world().setMissionObjectHidden(
            args[0].toString(), args[1].toBool()) ? 1 : 0);
    };
    auto setMissionObjectTransform = [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        // A live (server) scene object: SceneObject::setTransform.
        if (auto* scene = EngineObjects::get<SceneObject>(args[0].toString())) {
            applySceneTransform(scene, args[1].toString());
            return VMValue("");
        }
        return VMValue(Engine::instance().game().world().setMissionObjectTransform(
            args[0].toString(), args[1].toString()) ? 1 : 0);
    };
    auto mountMissionObjectImage = [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        return VMValue(Engine::instance().game().world().mountMissionObjectImage(
            args[0].toString(), args[1].toString(), args[2].toInt()) ? 1 : 0);
    };
    auto unmountMissionObjectImage = [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        return VMValue(Engine::instance().game().world().unmountMissionObjectImage(
            args[0].toString(), args[1].toInt()) ? 1 : 0);
    };
    tsInstance->registerNative("setHidden", setMissionObjectHidden);
    tsInstance->registerNative("setTransform", setMissionObjectTransform);
    tsInstance->registerNative("Debris::init", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        Point3F position{0,0,0}, velocity{0,0,0};
        const std::string positionText=args[1].toString(),velocityText=args[2].toString();
        std::sscanf(positionText.c_str(),"%f %f %f",&position.x,&position.y,&position.z);
        std::sscanf(velocityText.c_str(),"%f %f %f",&velocity.x,&velocity.y,&velocity.z);
        ScriptObject* object = ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (!object) return VMValue("");
        char pos[96], vel[96];
        std::snprintf(pos, sizeof(pos), "%g %g %g", position.x, position.y, position.z);
        std::snprintf(vel, sizeof(vel), "%g %g %g", velocity.x, velocity.y, velocity.z);
        object->fields["position"] = VMValue(pos);
        object->fields["velocity"] = VMValue(vel);
        if (auto* scene=EngineObjects::get<SceneObject>(args[0].toString())) {
            scene->transform[3]=position.x; scene->transform[7]=position.y; scene->transform[11]=position.z;
        }
        return VMValue("");
    });
    tsInstance->registerNative("mountImage", mountMissionObjectImage);
    tsInstance->registerNative("unmountImage", unmountMissionObjectImage);
    tsInstance->registerNative("activate", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, true);
    });
    tsInstance->registerNative("deactivate", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, false);
    });
    const std::array<const char*, 6> lifecycleClasses = {
        "StaticShape", "TSStatic", "Turret", "Item", "Player", "Vehicle"};
    for (const char* className : lifecycleClasses) {
        const std::string prefix = std::string(className) + "::";
        tsInstance->registerNative(prefix + "setHidden", setMissionObjectHidden);
        tsInstance->registerNative(prefix + "setTransform", setMissionObjectTransform);
        tsInstance->registerNative(prefix + "mountImage", mountMissionObjectImage);
        tsInstance->registerNative(prefix + "unmountImage", unmountMissionObjectImage);
        tsInstance->registerNative(prefix + "activate", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, true);
        });
        tsInstance->registerNative(prefix + "deactivate", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, false);
        });
        tsInstance->registerNative(prefix + "enable", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, true);
        });
        tsInstance->registerNative(prefix + "disable", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, false);
        });
    }
    tsInstance->registerNative("setMissionObjectEnabled", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
    });
    tsInstance->registerNative("enable", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, true);
    });
    tsInstance->registerNative("disable", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, false);
    });
    tsInstance->registerNative("PhysicalZone::setActive", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
        });
    tsInstance->registerNative("PhysicalZone::setEnabled", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
        });
    tsInstance->registerNative("ForceFieldBare::setEnabled", [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
        });
    vmInstance->registerNativeFunction("PhysicalZone::setActive", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
    });
    vmInstance->registerNativeFunction("PhysicalZone::setEnabled", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
    });
    vmInstance->registerNativeFunction("ForceFieldBare::setEnabled", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, args.size() > 1 && args[1].toBool());
    });
    vmInstance->registerNativeFunction("setHidden", setMissionObjectHidden);
    vmInstance->registerNativeFunction("setTransform", setMissionObjectTransform);
    vmInstance->registerNativeFunction("mountImage", mountMissionObjectImage);
    vmInstance->registerNativeFunction("unmountImage", unmountMissionObjectImage);
    vmInstance->registerNativeFunction("activate", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, true);
    });
    vmInstance->registerNativeFunction("deactivate", [setMissionObjectEnabled](const auto& args) {
        return setMissionObjectEnabled(args, false);
    });
    for (const char* className : lifecycleClasses) {
        const std::string prefix = std::string(className) + "::";
        vmInstance->registerNativeFunction((prefix + "setHidden").c_str(), setMissionObjectHidden);
        vmInstance->registerNativeFunction((prefix + "setTransform").c_str(), setMissionObjectTransform);
        vmInstance->registerNativeFunction((prefix + "mountImage").c_str(), mountMissionObjectImage);
        vmInstance->registerNativeFunction((prefix + "unmountImage").c_str(), unmountMissionObjectImage);
        vmInstance->registerNativeFunction((prefix + "activate").c_str(), [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, true);
        });
        vmInstance->registerNativeFunction((prefix + "deactivate").c_str(), [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, false);
        });
        vmInstance->registerNativeFunction((prefix + "enable").c_str(), [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, true);
        });
        vmInstance->registerNativeFunction((prefix + "disable").c_str(), [setMissionObjectEnabled](const auto& args) {
            return setMissionObjectEnabled(args, false);
        });
    }
    tsInstance->registerNative("setWaterLevel", setScriptWaterLevel);
    tsInstance->registerNative("setWaterType", setScriptWaterType);
    tsInstance->registerNative("setLiquidType", setScriptWaterType);
    tsInstance->registerNative("setWaterOpacity", setScriptWaterOpacity);
    tsInstance->registerNative("setWaterColor", setScriptWaterColor);
    tsInstance->registerNative("WaterBlock::setWaterLevel", setScriptWaterLevel);
    tsInstance->registerNative("WaterBlock::setWaterType", setScriptWaterType);
    tsInstance->registerNative("WaterBlock::setLiquidType", setScriptWaterType);
    tsInstance->registerNative("WaterBlock::setWaterOpacity", setScriptWaterOpacity);
    tsInstance->registerNative("WaterBlock::setOpacity", setScriptWaterOpacity);
    tsInstance->registerNative("WaterBlock::setWaterColor", setScriptWaterColor);
    tsInstance->registerNative("WaterBlock::setColor", setScriptWaterColor);

    tsInstance->registerNative("expandFilename", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string path = args[0].toString();
        if (path.empty()) return VMValue("");
        // Remove leading "./" if present
        if (path.size() >= 2 && path[0] == '.' && path[1] == '/')
            path = path.substr(2);
        std::error_code resolveError;
        const auto resolved = std::filesystem::canonical(path, resolveError);
        if (!resolveError) return VMValue(resolved.string());
        // Fallback: prepend working directory
        char* cwd = getcwd(nullptr, 0);
        if (cwd) {
            std::string result = std::string(cwd) + "/" + path;
            free(cwd);
            return VMValue(result);
        }
        return VMValue(path);
    });
    tsInstance->registerNative("fileName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string path = args[0].toString();
        const size_t slash = path.find_last_of("/\\");
        return VMValue(slash == std::string::npos ? path : path.substr(slash + 1));
    });
    tsInstance->registerNative("filePath", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string path = args[0].toString();
        const size_t slash = path.find_last_of("/\\");
        return VMValue(slash == std::string::npos ? "" : path.substr(0, slash + 1));
    });
    tsInstance->registerNative("fileBase", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string name = args[0].toString();
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name.erase(0, slash + 1);
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos && dot > 0) name.erase(dot);
        return VMValue(name);
    });
    tsInstance->registerNative("strToInt", [](const auto& args) -> VMValue {
        return VMValue(args.empty() ? 0 : args[0].toInt());
    });
    tsInstance->registerNative("strToFloat", [](const auto& args) -> VMValue {
        return VMValue(args.empty() ? 0.0f : args[0].toFloat());
    });

    // Register str functions
    tsInstance->registerNative("strLen", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue((int32_t)args[0].toString().size());
    });

    tsInstance->registerNative("strCmp", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        const int result = strcmp(args[0].toString().c_str(), args[1].toString().c_str());
        return VMValue(result < 0 ? -1 : result > 0 ? 1 : 0);
    });

    tsInstance->registerNative("strStr", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        auto pos = args[0].toString().find(args[1].toString());
        return VMValue(pos != std::string::npos ? (int32_t)pos : -1);
    });

    auto changeCase = [](const std::vector<VMValue>& args, bool upper) -> VMValue {
        std::string value = args.empty() ? "" : args[0].toString();
        for (char& c : value) {
            const unsigned char byte = (unsigned char)c;
            c = (char)(upper ? std::toupper(byte) : std::tolower(byte));
        }
        return VMValue(value);
    };
    tsInstance->registerNative("strLwr", [changeCase](const auto& args) {
        return changeCase(args, false);
    });
    tsInstance->registerNative("strUpr", [changeCase](const auto& args) {
        return changeCase(args, true);
    });
    // consoleFunctions.cc ltrim/rtrim/trim: space, newline and tab.
    static auto trimSpace = [](char c) { return c == ' ' || c == '\n' || c == '\t'; };
    tsInstance->registerNative("ltrim", [](const auto& args) -> VMValue {
        const std::string value = args.empty() ? "" : args[0].toString();
        size_t first = 0;
        while (first < value.size() && trimSpace(value[first])) ++first;
        return VMValue(value.substr(first));
    });
    tsInstance->registerNative("rtrim", [](const auto& args) -> VMValue {
        const std::string value = args.empty() ? "" : args[0].toString();
        size_t last = value.size();
        while (last > 0 && trimSpace(value[last - 1])) --last;
        return VMValue(value.substr(0, last));
    });
    tsInstance->registerNative("trim", [](const auto& args) -> VMValue {
        std::string value = args.empty() ? "" : args[0].toString();
        size_t first = 0;
        while (first < value.size() && trimSpace(value[first])) ++first;
        size_t last = value.size();
        while (last > first && trimSpace(value[last - 1])) --last;
        return VMValue(value.substr(first, last - first));
    });
    tsInstance->registerNative("strreplace", [](const auto& args) -> VMValue {
        if (args.size() < 3) return args.empty() ? VMValue("") : args[0];
        return VMValue(replaceAll(args[0].toString(), args[1].toString(), args[2].toString()));
    });

    tsInstance->registerNative("getWordCount", [](const auto& args) -> VMValue {
        return VMValue((int32_t)splitScriptWords(args.empty() ? "" : args[0].toString()).size());
    });
    tsInstance->registerNative("getWord", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        const int index = args[1].toInt();
        return index >= 0 && index < (int)words.size() ? VMValue(words[index]) : VMValue("");
    });
    tsInstance->registerNative("getWords", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        const int first = std::max(0, args[1].toInt());
        const int last = args.size() > 2 ? args[2].toInt() : INT_MAX;
        if (first >= (int)words.size() || last < first) return VMValue("");
        const int end = last == INT_MAX
            ? (int)words.size() : std::min((int)words.size(), last + 1);
        std::string result;
        for (int i = first; i < end; ++i) {
            if (!result.empty()) result += ' ';
            result += words[i];
        }
        return VMValue(result);
    });
    tsInstance->registerNative("getFieldCount", [](const auto& args) -> VMValue {
        return VMValue((int32_t)splitFields(args.empty() ? "" : args[0].toString()).size());
    });
    tsInstance->registerNative("getField", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const auto fields = splitFields(args[0].toString());
        const int index = args[1].toInt();
        return index >= 0 && index < (int)fields.size() ? VMValue(fields[index]) : VMValue("");
    });
    tsInstance->registerNative("getFields", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const auto fields = splitFields(args[0].toString());
        const int first = std::max(0, args[1].toInt());
        const int last = args.size() > 2 ? args[2].toInt() : INT_MAX;
        if (first >= (int)fields.size() || last < first) return VMValue("");
        const int end = last == INT_MAX
            ? (int)fields.size() : std::min((int)fields.size(), last + 1);
        std::string result;
        for (int i = first; i < end; ++i) {
            if (!result.empty()) result += '\t';
            result += fields[i];
        }
        return VMValue(result);
    });
    tsInstance->registerNative("firstWord", [](const auto& args) -> VMValue {
        return args.empty() ? VMValue("") : VMValue(splitScriptWords(args[0].toString()).empty() ? "" : splitScriptWords(args[0].toString())[0]);
    });
    tsInstance->registerNative("restWords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        std::string result;
        for (size_t i = 1; i < words.size(); ++i) {
            if (!result.empty()) result += ' ';
            result += words[i];
        }
        return VMValue(result);
    });

    tsInstance->registerNative("format", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string result = args[0].toString();
        for (size_t i = 1; i < args.size(); ++i)
            result = replaceAll(result, "%" + std::to_string(i), args[i].toString());
        return VMValue(result);
    });

    tsInstance->registerNative("strlen", [](const auto& args) -> VMValue {
        std::string v = args.empty() ? "" : args[0].toString();
        return VMValue((double)v.size());
    });
    // strcspn(str, reject): length of the prefix of str with no chars from reject
    tsInstance->registerNative("strcspn", [](const auto& args) -> VMValue {
        std::string v = args.empty() ? "" : args[0].toString();
        std::string reject = args.size() > 1 ? args[1].toString() : "";
        size_t len = 0;
        for (; len < v.size(); len++) {
            if (reject.find(v[len]) != std::string::npos) break;
        }
        return VMValue((double)len);
    });
    tsInstance->registerNative("getSubStr", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto s = args[0].toString();
        int start = args[1].toInt();
        int count = args[2].toInt();
        if (start < 0 || start >= (int)s.size() || count == 0) return VMValue("");
        return VMValue(s.substr(start, count < 0 ? std::string::npos : (size_t)count));
    });

    tsInstance->registerNative("isObject", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        if (name.empty()) return VMValue(0);
        auto& engine = ScriptEngine::instance();
        char* end = nullptr;
        const long id = std::strtol(name.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (engine.objectState((int)id, state)) return VMValue(1);
        }
        if (engine.findObject(name.c_str())) return VMValue(1);
        auto* item = Console::instance().find(name.c_str());
        if (item) return VMValue(1);
        return VMValue(0);
    });

    auto getObjectField = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const std::string objectName = args[0].toString();
        const std::string fieldName = args[1].toString();
        if (auto* object = namedScriptObject(objectName)) {
            if (const auto* value = findObjectField(object, fieldName)) return *value;
            return VMValue("");
        }
        for (const auto& missionObject : ScriptEngine::instance().missionObjects()) {
            bool matches = missionObject.name == objectName;
            if (!matches) {
                char* end = nullptr;
                const long id = std::strtol(objectName.c_str(), &end, 10);
                matches = end && *end == '\0' && id > 0 && missionObject.id == id;
            }
            if (!matches) continue;
            for (const auto& [field, value] : missionObject.fields)
                if (sameFieldName(field, fieldName)) return value;
            return VMValue("");
        }
        int objectId = 0;
        ScriptObjectState state;
        if (providerObjectId(objectName, objectId) && ScriptEngine::instance().objectState(objectId, state))
            return providerField(state, fieldName);
        return VMValue("");
    };
    auto getObjectDataField = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        if (auto* object = namedScriptObject(args[0].toString())) {
            const auto* datablock = findObjectField(object, "datablock");
            if (!datablock) return VMValue("");
            if (auto* dataObject = namedScriptObject(datablock->toString())) {
                if (const auto* value = findObjectField(dataObject, args[1].toString())) return *value;
            }
            return VMValue("");
        }
        int objectId = 0;
        ScriptObjectState state;
        if (!providerObjectId(args[0].toString(), objectId) ||
            !ScriptEngine::instance().objectState(objectId, state)) return VMValue("");
        // The provider exposes the datablock id, but not its field table.
        // Returning an empty value is safer than inventing a datablock field.
        return VMValue("");
    };
    auto setObjectField = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* object = namedScriptObject(args[0].toString());
        if (!object) {
            int objectId = 0;
            if (!providerObjectId(args[0].toString(), objectId)) return VMValue(0);
            const std::string fieldName = args[1].toString();
            if (sameFieldName(fieldName, "health"))
                return VMValue(ScriptEngine::instance().mutateHealth(objectId, args[2].toFloat()) ? 1 : 0);
            if (sameFieldName(fieldName, "energy"))
                return VMValue(ScriptEngine::instance().mutateEnergy(objectId, args[2].toFloat()) ? 1 : 0);
            if (sameFieldName(fieldName, "repairRate"))
                return VMValue(ScriptEngine::instance().mutateRepairRate(objectId, args[2].toFloat()) ? 1 : 0);
            if (sameFieldName(fieldName, "team"))
                return VMValue(ScriptEngine::instance().mutateTeam(objectId, args[2].toInt()) ? 1 : 0);
            if (sameFieldName(fieldName, "velocity")) {
                Point3F velocity;
                if (!parseVector(args[2], velocity)) return VMValue(0);
                return VMValue(ScriptEngine::instance().mutateVelocity(objectId, velocity) ? 1 : 0);
            }
            return VMValue(0);
        }
        const std::string fieldName = args[1].toString();
        return VMValue(ScriptEngine::instance().setObjectField(object, fieldName, args[2]) ? 1 : 0);
    };
    auto setObjectDataField = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* object = namedScriptObject(args[0].toString());
        if (!object) return VMValue(0);
        const auto* datablock = findObjectField(object, "datablock");
        auto* dataObject = datablock ? namedScriptObject(datablock->toString()) : nullptr;
        if (!dataObject) return VMValue(0);
        const std::string fieldName = args[1].toString();
        return VMValue(ScriptEngine::instance().setObjectField(dataObject, fieldName, args[2]) ? 1 : 0);
    };
    auto getGroup = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.empty()) return VMValue("");
        auto* object = namedScriptObject(args[0].toString());
        if (!object) return VMValue("");
        auto& engine = ScriptEngine::instance();
        if (const auto it = object->internals.find("__parent"); it != object->internals.end())
            if (auto* group = engine.findObject(it->second.toString().c_str()))
                return VMValue(engine.objectId(group));
        if (const auto it = object->internals.find("parent"); it != object->internals.end()) return it->second;
        return VMValue("");
    };
    auto getGroupCount = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& engine = ScriptEngine::instance();
        const std::string group = engine.canonicalName(args[0].toString());
        ScriptObject* groupObject = namedScriptObject(group);
        if (!groupObject) return VMValue(0);
        // Members added with add() plus objects declared inside the group.
        // Members, plus objects linked only by a declared parent.
        int count = groupObject->internals["__childCount"].toInt();
        const std::string groupKey = engine.objectKey(groupObject);
        for (const auto& [name, object] : ScriptEngine::instance().objects) {
            if (!object) continue;
            const auto it = object->internals.find("parent");
            if (it == object->internals.end() || engine.findObject(it->second.toString().c_str()) != groupObject)
                continue;
            const auto member = object->internals.find("__parent");
            if (member != object->internals.end() && member->second.toString() == groupKey) continue;
            ++count;
        }
        return VMValue(count);
    };
    // getField/setField(text, index[, value]) are TAB-field string functions;
    // a numeric field text ("5") is never an object id.
    auto getFieldString = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const int index = args[1].toInt();
        const auto fields = splitFields(args[0].toString());
        return index >= 0 && index < (int)fields.size() ? VMValue(fields[index]) : VMValue("");
    };
    auto setFieldValue = [](const std::vector<VMValue>& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto fields = splitFields(args[0].toString());
        const int index = args[1].toInt();
        if (index < 0) return VMValue("");
        while ((int)fields.size() <= index) fields.emplace_back();
        fields[index] = args[2].toString();
        std::string result;
        for (const auto& field : fields) {
            if (!result.empty()) result += '\t';
            result += field;
        }
        return VMValue(result);
    };
    tsInstance->registerNative("getField", getFieldString);
    tsInstance->registerNative("getFieldValue", getObjectField);
    tsInstance->registerNative("getDataField", getObjectDataField);
    tsInstance->registerNative("setField", setFieldValue);
    tsInstance->registerNative("setFieldValue", setObjectField);
    tsInstance->registerNative("setDataField", setObjectDataField);
    tsInstance->registerNative("getGroup", getGroup);
    tsInstance->registerNative("getCount", getGroupCount);
    vmInstance->registerNativeFunction("getField", getFieldString);
    vmInstance->registerNativeFunction("getFieldValue", getObjectField);
    vmInstance->registerNativeFunction("getDataField", getObjectDataField);
    vmInstance->registerNativeFunction("setField", setFieldValue);
    vmInstance->registerNativeFunction("setFieldValue", setObjectField);
    vmInstance->registerNativeFunction("setDataField", setObjectDataField);
    vmInstance->registerNativeFunction("getGroup", getGroup);
    vmInstance->registerNativeFunction("getCount", getGroupCount);

    auto objectState = [](const std::vector<VMValue>& args, ScriptObjectState& state) {
        if (args.empty()) return false;
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        return end && *end == '\0' && id > 0 &&
               ScriptEngine::instance().objectState((int)id, state);
    };
    auto getDataBlock = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        return VMValue(objectState(args, state) ? state.datablockId : 0);
    };
    auto getClassName = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        return VMValue(objectState(args, state) ? state.className : "");
    };
    auto getShapeFile = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        return VMValue(objectState(args, state) ? state.shapeName : "");
    };
    auto getObjectName = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        if (objectState(args, state)) return VMValue(state.name);
        if (!args.empty()) {
            if (auto* object = namedScriptObject(args[0].toString())) return VMValue(scriptObjectName(object));
        }
        return VMValue("");
    };
    auto getPosition = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        if (!objectState(args, state)) {
            if (args.empty()) return VMValue("0 0 0");
            Point3F position;
            if (!Engine::instance().game().world().getMissionObjectPosition(args[0].toString(), position))
                return VMValue("0 0 0");
            char value[96];
            snprintf(value, sizeof(value), "%g %g %g", position.x, position.y, position.z);
            return VMValue(value);
        }
        char value[96];
        snprintf(value, sizeof(value), "%g %g %g", state.position.x,
                 state.position.y, state.position.z);
        return VMValue(value);
    };
    auto getTeam = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        return VMValue(objectState(args, state) ? state.teamId : 0);
    };
    auto getState = [objectState](const auto& args) -> VMValue {
        ScriptObjectState state;
        return VMValue(objectState(args, state) ? state.state : 0);
    };
    tsInstance->registerNative("getDataBlock", getDataBlock);
    tsInstance->registerNative("getClassName", getClassName);
    tsInstance->registerNative("getShapeFile", getShapeFile);
    tsInstance->registerNative("getName", getObjectName);
    tsInstance->registerNative("getPosition", getPosition);
    tsInstance->registerNative("getScale", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("1 1 1");
        if (SceneObject* object=EngineObjects::get<SceneObject>(args[0].toString())) {
            char value[96];
            std::snprintf(value,sizeof(value),"%g %g %g",object->scale[0],object->scale[1],object->scale[2]);
            return VMValue(value);
        }
        Point3F scale;
        if (!Engine::instance().game().world().getMissionObjectScale(args[0].toString(), scale))
            return VMValue("1 1 1");
        char value[96];
        snprintf(value, sizeof(value), "%g %g %g", scale.x, scale.y, scale.z);
        return VMValue(value);
    });
    tsInstance->registerNative("getTeam", getTeam);
    tsInstance->registerNative("setTeam", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int objectId = args[0].toInt();
        const int team = args[1].toInt();
        if (objectId <= 0 || team < 0) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateTeam(objectId, team) ? 1 : 0);
    });
    tsInstance->registerNative("getState", getState);
    tsInstance->registerNative("getDamageState", getState);

    // call(%func, %a1, %a2, ...) — invoke the function named by the first
    // argument, forwarding the rest. T2 uses this for callbacks stored in
    // string variables (message dialogs, canned chat, save/load validation).
    // Dispatch mirrors the interpreter: natives → script/DSO functions → console commands.
    tsInstance->registerNative("call", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string fn = args[0].toString();
        std::vector<VMValue> callArgs(args.begin() + 1, args.end());
        auto* ts = Engine::instance().script().ts();
        if (!ts) return VMValue(0);
        std::string lower = fn;
        for (auto& c : lower) c = (char)tolower((unsigned char)c);
        const auto& natives = ts->getNatives();
        auto nit = natives.find(lower);
        if (nit != natives.end()) return nit->second(callArgs);
        if (ts->hasFunction(fn)) return ts->callFunction(fn, callArgs);
        auto* item = Console::instance().find(fn.c_str());
        if (item && item->type == Console::ConsoleItem::Command) {
            std::vector<std::string> argStorage;
            argStorage.reserve(callArgs.size());
            for (auto& a : callArgs) argStorage.push_back(a.toString());
            std::vector<const char*> argv;
            argv.reserve(callArgs.size() + 1);
            argv.push_back(fn.c_str());
            for (auto& s : argStorage) argv.push_back(s.c_str());
            item->cmd((int32_t)argv.size(), argv.data());
            return VMValue(1);
        }
        return VMValue(0);
    });

    tsInstance->registerNative("isDemo", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isDemoMode() ? 1 : 0);
    });
    tsInstance->registerNative("isDemoPlaying", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isDemoPlaying() ? 1 : 0);
    });
    // The retail engine's name for the same state (commanderMap.cs).
    tsInstance->registerNative("isPlayingDemo", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isDemoPlaying() ? 1 : 0);
    });
    tsInstance->registerNative("isServer", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isServer() ? 1 : 0);
    });
    tsInstance->registerNative("isClient", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isClient() ? 1 : 0);
    });
    auto controlObject = [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().controlObjectId());
    };
    auto cameraObject = [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().cameraObjectId());
    };
    tsInstance->registerNative("GameConnection::sendLOSTarget", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().hasGame() && Engine::instance().game().sendLOSTarget() ? 1 : 0);
    });
    // GameConnection::chaseCam(size): the client's chase camera queue.
    tsInstance->registerNative("GameConnection::chaseCam", [](const auto& args) -> VMValue {
        if (!Engine::instance().hasGame()) return VMValue(0);
        const int size = args.size() > 1 ? std::atoi(args[1].toString().c_str()) : 0;
        return VMValue(Engine::instance().game().setChaseQueueSize(size) ? 1 : 0);
    });
    tsInstance->registerNative("getControlObject", controlObject);
    tsInstance->registerNative("getControlObjectId", controlObject);
    tsInstance->registerNative("ServerConnection::getControlObject", controlObject);
    // The t2launch hook's hook_hud_demo_heading(): the control object's view
    // heading in degrees clockwise from north (0-360), or "" with no view.
    // Torch's view is the camera the scene is drawn from.
    tsInstance->registerNative("hook_hud_demo_heading", [](const auto&) -> VMValue {
        if (!Engine::instance().hasGame() || !Engine::instance().hasRenderer()) return VMValue("");
        const Game::State state = Engine::instance().game().state();
        if (state != Game::Playing && state != Game::Dead) return VMValue("");
        const Renderer& r = Engine::instance().renderer();
        // Y-up view to Torque: east x, north -z.
        const float east = r.cameraTarget.x - r.cameraPos.x;
        const float north = -(r.cameraTarget.z - r.cameraPos.z);
        if (!std::isfinite(east) || !std::isfinite(north) || east * east + north * north < 1e-8f)
            return VMValue("");
        float heading = std::atan2(east, north) * 57.29577951f;
        if (heading < 0.0f) heading += 360.0f;
        if (heading >= 360.0f) heading -= 360.0f;
        char text[32];
        snprintf(text, sizeof(text), "%.3f", heading);
        return VMValue(text);
    });
    // The t2launch hook's hook_hud_demo_compass_markers(north, east, south, west, strip):
    // the hook records the script's bitmap control IDs so its native compass can
    // replace them. Torch draws the horizon compass itself (radar_hud.cpp) from the
    // same textures, so the IDs are only validated like the hook does.
    tsInstance->registerNative("hook_hud_demo_compass_markers", [](const auto& args) -> VMValue {
        if (args.size() != 5) return VMValue("expected north, east, south, west, and strip bitmap IDs");
        for (const auto& id : args) {
            const std::string text = id.toString();
            if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos || std::atoll(text.c_str()) <= 0)
                return VMValue("invalid bitmap control ID");
        }
        return VMValue("ok");
    });
    // memPatch(address, bytes [, sha256:<hex>]): see script/mem_patch.h. Only
    // torch.cfg's memPatch setting enables writes; scripts can't change it.
    tsInstance->registerNative("memPatch", [](const auto& args) -> VMValue {
        std::vector<std::string> text;
        text.reserve(args.size());
        for (const auto& arg : args) text.push_back(arg.toString());
        return VMValue(MemPatch::run(text));
    });
    tsInstance->registerNative("GameConnection::getControlObject", controlObject);
    tsInstance->registerNative("setControlObject", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int connectionId = args[0].toInt();
        const int objectId = args[1].toInt();
        if (connectionId < 0 || objectId <= 0) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateControlObject(connectionId, objectId) ? 1 : 0);
    });
    tsInstance->registerNative("ServerConnection::setControlObject", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int connectionId = args[0].toInt();
        const int objectId = args[1].toInt();
        if (connectionId < 0 || objectId <= 0) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateControlObject(connectionId, objectId) ? 1 : 0);
    });
    tsInstance->registerNative("GameConnection::setControlObject", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int connectionId = args[0].toInt();
        const int objectId = args[1].toInt();
        if (connectionId < 0 || objectId <= 0) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateControlObject(connectionId, objectId) ? 1 : 0);
    });
    tsInstance->registerNative("getCameraObject", cameraObject);
    tsInstance->registerNative("ServerConnection::getCameraObject", cameraObject);
    tsInstance->registerNative("GameConnection::getCameraObject", cameraObject);
    vmInstance->registerNativeFunction("isServer", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isServer() ? 1 : 0);
    });
    vmInstance->registerNativeFunction("isClient", [](const auto&) -> VMValue {
        return VMValue(ScriptEngine::instance().isClient() ? 1 : 0);
    });
    vmInstance->registerNativeFunction("getControlObject", controlObject);
    vmInstance->registerNativeFunction("getControlObjectId", controlObject);
    vmInstance->registerNativeFunction("ServerConnection::getControlObject", controlObject);
    vmInstance->registerNativeFunction("GameConnection::getControlObject", controlObject);
    vmInstance->registerNativeFunction("getCameraObject", cameraObject);
    vmInstance->registerNativeFunction("ServerConnection::getCameraObject", cameraObject);
    vmInstance->registerNativeFunction("GameConnection::getCameraObject", cameraObject);

    auto connectionState = [] { return ScriptEngine::instance().connectionState(); };
    tsInstance->registerNative("getServerAddress", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().serverAddress);
    });
    tsInstance->registerNative("getServerPort", [connectionState](const auto&) -> VMValue {
        return VMValue((int32_t)connectionState().serverPort);
    });
    tsInstance->registerNative("getClientName", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().clientName);
    });
    tsInstance->registerNative("getClientId", [connectionState](const auto&) -> VMValue {
        return VMValue((int32_t)connectionState().clientId);
    });
    tsInstance->registerNative("getMissionName", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().missionName);
    });
    tsInstance->registerNative("getMissionType", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().missionType);
    });
    tsInstance->registerNative("getMissionCRC", [connectionState](const auto&) -> VMValue {
        return VMValue((int32_t)connectionState().missionCrc);
    });
    tsInstance->registerNative("isOnline", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().online ? 1 : 0);
    });
    tsInstance->registerNative("isObserver", [connectionState](const auto&) -> VMValue {
        return VMValue(connectionState().observer ? 1 : 0);
    });

    // String utility functions
    auto wordCount = [](const std::string& s) -> int {
        int count = 0;
        bool inWord = false;
        for (char c : s) {
            if (c == ' ' || c == '\t') { inWord = false; }
            else if (!inWord) { inWord = true; count++; }
        }
        return count;
    };

    auto getWord = [&](const std::string& s, int idx) -> std::string {
        int count = 0;
        size_t start = 0;
        bool inWord = false;
        for (size_t i = 0; i <= s.size(); i++) {
            if (i == s.size() || s[i] == ' ' || s[i] == '\t') {
                if (inWord) {
                    if (count == idx) return s.substr(start, i - start);
                    inWord = false;
                    count++;
                }
            } else if (!inWord) {
                inWord = true;
                start = i;
            }
        }
        return "";
    };

    tsInstance->registerNative("getWord", [getWord](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        return VMValue(getWord(args[0].toString(), args[1].toInt()));
    });

    tsInstance->registerNative("setWord", [getWord](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        std::string s = args[0].toString();
        int idx = args[1].toInt();
        std::string val = args[2].toString();
        std::string result;
        int count = 0;
        size_t start = 0;
        bool inWord = false;
        for (size_t i = 0; i <= s.size(); i++) {
            if (i == s.size() || s[i] == ' ' || s[i] == '\t') {
                if (inWord) {
                    if (count == idx) {
                        result += val;
                    } else {
                        result += s.substr(start, i - start);
                    }
                    inWord = false;
                    count++;
                }
                if (i < s.size()) result += s[i];
            } else if (!inWord) {
                inWord = true;
                start = i;
            }
        }
        if (idx >= count) {
            if (!result.empty() && result.back() != ' ') result += ' ';
            result += val;
        }
        return VMValue(result);
    });

    tsInstance->registerNative("firstWord", [getWord](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        return VMValue(getWord(args[0].toString(), 0));
    });

    tsInstance->registerNative("restWords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        size_t pos = s.find_first_not_of(" \t");
        if (pos == std::string::npos) return VMValue("");
        pos = s.find_first_of(" \t", pos);
        if (pos == std::string::npos) return VMValue("");
        pos = s.find_first_not_of(" \t", pos);
        if (pos == std::string::npos) return VMValue("");
        return VMValue(s.substr(pos));
    });

    tsInstance->registerNative("getWordCount", [wordCount](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(wordCount(args[0].toString()));
    });

    tsInstance->registerNative("getFieldCount", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string s = args[0].toString();
        if (s.empty()) return VMValue(0);
        int count = 1;
        for (char c : s) if (c == '\t') count++;
        return VMValue(count);
    });

    tsInstance->registerNative("strReplace", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        std::string s = args[0].toString();
        std::string from = args[1].toString();
        std::string to = args[2].toString();
        if (from.empty()) return VMValue(s);
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos) {
            s.replace(pos, from.length(), to);
            pos += to.length();
        }
        return VMValue(s);
    });

    tsInstance->registerNative("strlwr", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        for (char& c : s) c = tolower(c);
        return VMValue(s);
    });

    tsInstance->registerNative("rtrim", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
        return VMValue(s);
    });

    tsInstance->registerNative("strupr", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        for (char& c : s) c = toupper(c);
        return VMValue(s);
    });

    // console.cc collapseEscape: \xHH, \cN colour codes (T2's table), \cr \cp
    // \co, else charConv (\n \t \r, otherwise the character). A malformed
    // \x or \c stops the conversion where it is, as the engine's does.
    tsInstance->registerNative("collapseEscape", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string in = args[0].toString();
        static const char colour[10] = {0x2, 0x3, 0x4, 0x5, 0x6, 0x7, 0x8, 0xb, 0xc, 0xe};
        auto hex = [](char h) -> int {
            if (h >= '0' && h <= '9') return h - '0';
            if (h >= 'A' && h <= 'F') return h - 'A' + 10;
            if (h >= 'a' && h <= 'f') return h - 'a' + 10;
            return -1;
        };
        std::string out;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] != '\\' || i + 1 >= in.size()) { out += in[i]; continue; }
            const char next = in[i + 1];
            if (next == 'x') {
                const int hi = i + 2 < in.size() ? hex(in[i + 2]) : -1;
                const int lo = i + 3 < in.size() ? hex(in[i + 3]) : -1;
                if (hi < 0 || lo < 0) { out += in.substr(i); break; }
                out += (char)(hi * 16 + lo);
                i += 3;
            } else if (next == 'c') {
                const char code = i + 2 < in.size() ? in[i + 2] : '\0';
                if (code == 'r') out += (char)15;
                else if (code == 'p') out += (char)16;
                else if (code == 'o') out += (char)17;
                else if (code >= '0' && code <= '9') out += colour[code - '0'];
                else { out += in.substr(i); break; }
                i += 2;
            } else {
                out += next == 'n' ? '\n' : next == 't' ? '\t' : next == 'r' ? '\r' : next;
                ++i;
            }
        }
        return VMValue(out);
    });

    tsInstance->registerNative("setLogMode", [](const auto& args) -> VMValue {
        return VMValue(1);
    });

    tsInstance->registerNative("strchr", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        std::string s = args[0].toString();
        std::string ch = args[1].toString();
        if (ch.empty()) return VMValue(-1);
        auto pos = s.find(ch[0]);
        return VMValue(pos != std::string::npos ? (int32_t)pos : -1);
    });

    tsInstance->registerNative("stripChars", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        std::string s = args[0].toString();
        std::string chars = args[1].toString();
        std::string result;
        for (char c : s) {
            if (chars.find(c) == std::string::npos) result += c;
        }
        return VMValue(result);
    });


    tsInstance->registerNative("strcmp", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        const int result = strcmp(args[0].toString().c_str(), args[1].toString().c_str());
        return VMValue(result < 0 ? -1 : result > 0 ? 1 : 0);
    });

    // Canvas / window
    tsInstance->registerNative("createCanvas", [](const auto&) -> VMValue {
        // Create the GuiCanvas ScriptObject for the GUI renderer
        auto* canvas = new ScriptObject;
        canvas->className = "GuiCanvas";
        canvas->name = "Canvas";
        canvas->fields["position"] = VMValue("0 0");
        ScriptEngine::instance().addObject(canvas);
        // The canvas opens in the preferred mode: $pref::Video::resolution
        // full screen, $pref::Video::windowedRes windowed.
        TorqueScript* ts = ScriptEngine::instance().ts();
        const bool fullScreen = ts && ts->getGlobal("$pref::Video::fullScreen").toBool();
        const std::string res = ts ? ts->getGlobal(
            fullScreen ? "$pref::Video::resolution" : "$pref::Video::windowedRes").toString() : "";
        int width = 0, height = 0, bpp = 32;
        sscanf(res.c_str(), "%d %d %d", &width, &height, &bpp);
        applyScreenMode(width, height, bpp, fullScreen);
        auto& platform = Engine::instance().platform();
        if (ts) {
            const VMValue gammaPref = ts->getGlobal("$pref::OpenGL::gammaCorrection");
            // An unset pref reads back as empty or 0; leave the image alone then.
            const std::string gammaText = gammaPref.toString();
            if (!gammaText.empty() && gammaText != "0")
                platform.setGamma(0.5f + 1.5f * std::clamp((float)gammaPref.toDouble(), 0.0f, 1.0f));
        }
        canvas->fields["extent"] = VMValue(std::to_string(platform.width()) + " " +
                                           std::to_string(platform.height()));
        Console::instance().printf(LogLevel::Info, "GUI: created GuiCanvas");
        return VMValue(1);
    });

    // Package management
    tsInstance->registerNative("activatePackage", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        auto* ts = ScriptEngine::instance().ts();
        if (!ts || !ts->activatePackage(name)) return VMValue(0);
        return VMValue(1);
    });
    tsInstance->registerNative("deactivatePackage", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ts = ScriptEngine::instance().ts();
        if (!ts || !ts->deactivatePackage(args[0].toString())) return VMValue(0);
        return VMValue(1);
    });
    tsInstance->registerNative("isActivePackage", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ts = ScriptEngine::instance().ts();
        if (ts) return VMValue(ts->isActivePackage(args[0].toString()) ? 1 : 0);
        const std::string wanted = args[0].toString();
        const int count = Console::instance().getIntVariable("$TotalNumberOfPackages", 0);
        for (int i = 0; i < count; ++i) {
            const std::string key = "$Package[" + std::to_string(i) + "]";
            if (Console::instance().getStringVariable(key.c_str(), "") == wanted)
                return VMValue(1);
        }
        return VMValue(0);
    });


    tsInstance->registerNative("setRandomSeed", [](const auto& args) -> VMValue {
        if (!args.empty()) srand((unsigned int)args[0].toInt());
        return VMValue(1);
    });

    tsInstance->registerNative("fileBase", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string path = args[0].toString();
        size_t slash = path.rfind('/');
        if (slash == std::string::npos) slash = path.rfind('\\');
        if (slash == std::string::npos) slash = 0; else slash++;
        size_t dot = path.rfind('.');
        if (dot == std::string::npos || dot < slash) dot = path.size();
        return VMValue(path.substr(slash, dot - slash));
    });

    tsInstance->registerNative("openForRead", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string objName = args[0].toString();
        std::string path = args.size() > 1 ? args[1].toString() : "";
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue(0);
        std::vector<uint8_t> data;
        if (!Engine::instance().fs().readFile(path.c_str(), data)) {
            const std::string outDir = Console::instance().getStringVariable("outputDir", "");
            const std::string modPath = Console::instance().getStringVariable("modPath", "base");
            if (outDir.empty()) return VMValue(0);
            std::ifstream file(outDir + "/" + modPath + "/" + path, std::ios::binary);
            if (!file) return VMValue(0);
            data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }
        if (path.find("prefs/") == 0) {
            const std::string content(data.begin(), data.end());
            if (content.find("// Tribes 2 Input Map File") == std::string::npos &&
                content.find(".bind(") != std::string::npos) {
                const std::string header = "// Tribes 2 Input Map File\n";
                data.insert(data.begin(), header.begin(), header.end());
            }
        }
        sobj->internals["__fo_data"] = VMValue(std::string(data.begin(), data.end()));
        sobj->internals["__fo_pos"] = VMValue(0);
        return VMValue(1);
    });
    tsInstance->registerNative("isEOF", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(1);
        std::string objName = args[0].toString();
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue(1);
        auto dit = sobj->internals.find("__fo_data");
        if (dit == sobj->internals.end()) return VMValue(1);
        auto pit = sobj->internals.find("__fo_pos");
        if (pit == sobj->internals.end()) return VMValue(1);
        return VMValue((int32_t)(pit->second.toInt() >= (int32_t)dit->second.str.size()));
    });
    tsInstance->registerNative("readLine", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string objName = args[0].toString();
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue("");
        auto dit = sobj->internals.find("__fo_data");
        if (dit == sobj->internals.end()) return VMValue("");
        auto pit = sobj->internals.find("__fo_pos");
        if (pit == sobj->internals.end()) return VMValue("");
        std::string& data = dit->second.str;
        int32_t& pos = pit->second.i;
        if (pos >= (int32_t)data.size()) return VMValue("");
        size_t end = data.find('\n', pos);
        std::string line;
        if (end == std::string::npos) {
            line = data.substr(pos);
            pos = (int32_t)data.size();
        } else {
            line = data.substr(pos, end - pos);
            pos = (int32_t)(end + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
        }
        return VMValue(line);
    });
    tsInstance->registerNative("close", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(1);
        std::string objName = args[0].toString();
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (sobj) {
            auto dit = sobj->internals.find("__fo_data");
            auto pit = sobj->internals.find("__fo_path");
            if (dit != sobj->internals.end() && pit != sobj->internals.end()) {
                // FileObject: flush the accumulated buffer to disk. openForAppend
                // preloads existing content into the buffer, so a full-buffer
                // write is equivalent to appending.
                std::string path = pit->second.toString();
                std::string outDir = Console::instance().getStringVariable("outputDir", "");
                std::string modPath = Console::instance().getStringVariable("modPath", "base");
                std::string fullPath;
                if (!path.empty() && path[0] == '/') {
                    fullPath = path;
                } else if (!outDir.empty()) {
                    // Same root the engine uses for prefs/ exports
                    fullPath = outDir + "/" + modPath + "/" + path;
                } else {
                    fullPath = path;
                }
                auto slash = fullPath.rfind('/');
                if (slash != std::string::npos) {
                    std::string dir = fullPath.substr(0, slash);
                    std::error_code directoryError; std::filesystem::create_directory(dir, directoryError);
                }
                FILE* f = fopen(fullPath.c_str(), "w");
                if (f) { fwrite(dit->second.str.data(), 1, dit->second.str.size(), f); fclose(f); }
            }
            sobj->internals.erase("__fo_data");
            sobj->internals.erase("__fo_pos");
            sobj->internals.erase("__fo_path");
        }
        return VMValue(1);
    });

    tsInstance->registerNative("stricmp", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string a = args[0].toString(), b = args[1].toString();
        for (auto& c : a) c = tolower((unsigned char)c);
        for (auto& c : b) c = tolower((unsigned char)c);
        return VMValue(strcmp(a.c_str(), b.c_str()));
    });

    tsInstance->registerNative("strpos", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        std::string haystack = args[0].toString();
        std::string needle = args[1].toString();
        size_t offset = args.size() > 2 ? std::max(0, args[2].toInt()) : 0;
        if (offset >= haystack.size()) return VMValue(-1);
        size_t pos = haystack.find(needle, offset);
        return VMValue(pos != std::string::npos ? (int32_t)pos : -1);
    });

    tsInstance->registerNative("getWords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        int startIdx = args.size() > 1 ? args[1].toInt() : 0;
        int endIdx = args.size() > 2 ? args[2].toInt() : -1;
        std::string result;
        size_t pos = 0;
        int count = 0;
        while (pos <= s.size() && count <= endIdx) {
            size_t start = s.find_first_not_of(" \t\n", pos);
            if (start == std::string::npos) break;
            size_t end = s.find_first_of(" \t\n", start);
            if (end == std::string::npos) end = s.size();
            if (count >= startIdx && (endIdx < 0 || count <= endIdx)) {
                if (!result.empty()) result += " ";
                result += s.substr(start, end - start);
            }
            count++;
            pos = end + 1;
        }
        return VMValue(result);
    });

    tsInstance->registerNative("deleteFile", [](const auto& args) -> VMValue {
        if (args.size() != 1 || !Engine::instance().filesys) return VMValue(0);
        return VMValue(Engine::instance().fs().removeFile(args[0].toString().c_str()) ? 1 : 0);
    });

    // Sim::getCurrentTime.
    tsInstance->registerNative("getSimTime", [](const auto&) -> VMValue {
        return VMValue((int32_t)(SimState::simTime() * 1000.0));
    });
    tsInstance->registerNative("getRealTime", [](const auto&) -> VMValue {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
        // Torque exposes this platform clock as a 32-bit millisecond value.
        return VMValue((int32_t)(uint32_t)millis);
    });

    tsInstance->registerNative("strToPlayerName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        return VMValue(args[0].toString());
    });

    tsInstance->registerNative("stripTrailingSpaces", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        size_t end = s.find_last_not_of(" \t\r\n");
        return VMValue(end == std::string::npos ? "" : s.substr(0, end + 1));
    });

    tsInstance->registerNative("stripLeadingSpaces", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        size_t start = s.find_first_not_of(" \t\r\n");
        return VMValue(start == std::string::npos ? "" : s.substr(start));
    });

    tsInstance->registerNative("stripSpaces", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string s = args[0].toString();
        std::string result;
        for (char c : s) if (c != ' ' && c != '\t' && c != '\r' && c != '\n') result += c;
        return VMValue(result);
    });


    // Math functions
    tsInstance->registerNative("mSin", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(sin(args[0].toDouble()));
    });
    tsInstance->registerNative("mCos", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(cos(args[0].toDouble()));
    });
    tsInstance->registerNative("mTan", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(tan(args[0].toDouble()));
    });
    tsInstance->registerNative("mAsin", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(asin(args[0].toDouble()));
    });
    tsInstance->registerNative("mAcos", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(acos(args[0].toDouble()));
    });
    tsInstance->registerNative("mAtan", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        if (args.size() > 1) return VMValue(atan2(args[0].toDouble(), args[1].toDouble()));
        return VMValue(atan(args[0].toDouble()));
    });
    // math/mConsoleFunctions.cc: mRadToDeg / mDegToRad and the solvers
    // ("<count> <roots...>", unsolved roots 0).
    tsInstance->registerNative("mRadToDeg", [](const auto& args) -> VMValue {
        return VMValue(args.empty() ? 0.0f : (float)args[0].toDouble() * (180.0f / (float)M_PI));
    });
    tsInstance->registerNative("mDegToRad", [](const auto& args) -> VMValue {
        return VMValue(args.empty() ? 0.0f : (float)args[0].toDouble() * ((float)M_PI / 180.0f));
    });
    auto solverArg = [](const auto& args, size_t i) { return i < args.size() ? (float)args[i].toDouble() : 0.0f; };
    tsInstance->registerNative("mSolveQuadratic", [solverArg](const auto& args) -> VMValue {
        float x[2] = {0, 0};
        const uint32_t n = ProjectileAim::solveQuadratic(solverArg(args, 0), solverArg(args, 1), solverArg(args, 2), x);
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%u %g %g", n, x[0], x[1]);
        return VMValue(buffer);
    });
    tsInstance->registerNative("mSolveCubic", [solverArg](const auto& args) -> VMValue {
        float x[3] = {0, 0, 0};
        const uint32_t n = ProjectileAim::solveCubic(solverArg(args, 0), solverArg(args, 1), solverArg(args, 2),
                                                     solverArg(args, 3), x);
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%u %g %g %g", n, x[0], x[1], x[2]);
        return VMValue(buffer);
    });
    tsInstance->registerNative("mSolveQuartic", [solverArg](const auto& args) -> VMValue {
        float x[4] = {0, 0, 0, 0};
        const uint32_t n = ProjectileAim::solveQuartic(solverArg(args, 0), solverArg(args, 1), solverArg(args, 2),
                                                       solverArg(args, 3), solverArg(args, 4), x);
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%u %g %g %g %g", n, x[0], x[1], x[2], x[3]);
        return VMValue(buffer);
    });
    tsInstance->registerNative("mSqrt", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(sqrt(args[0].toDouble()));
    });
    tsInstance->registerNative("mAbs", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(fabs(args[0].toDouble()));
    });
    // The retail mMod(num, div): dAtoi(num) % dAtoi(div).
    tsInstance->registerNative("mMod", [](const auto& args) -> VMValue {
        const int num = args.size() > 0 ? std::atoi(args[0].toString().c_str()) : 0;
        const int div = args.size() > 1 ? std::atoi(args[1].toString().c_str()) : 0;
        return VMValue(div != 0 ? num % div : 0);
    });
    tsInstance->registerNative("mFloor", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(floor(args[0].toDouble()));
    });
    tsInstance->registerNative("mCeil", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(ceil(args[0].toDouble()));
    });
    tsInstance->registerNative("mRound", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(round(args[0].toDouble()));
    });
    tsInstance->registerNative("mClampF", [](const auto& args) -> VMValue {
        if (args.size() < 3) return args.empty() ? VMValue(0.0) : args[0];
        double lo = args[1].toDouble();
        double hi = args[2].toDouble();
        if (lo > hi) std::swap(lo, hi);
        return VMValue(std::clamp(args[0].toDouble(), lo, hi));
    });
    tsInstance->registerNative("mClampI", [](const auto& args) -> VMValue {
        if (args.size() < 3) return args.empty() ? VMValue(0) : VMValue(args[0].toInt());
        int lo = args[1].toInt();
        int hi = args[2].toInt();
        if (lo > hi) std::swap(lo, hi);
        return VMValue(std::clamp(args[0].toInt(), lo, hi));
    });
    tsInstance->registerNative("mPow", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0.0);
        return VMValue(pow(args[0].toDouble(), args[1].toDouble()));
    });
    tsInstance->registerNative("mLog", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        return VMValue(log(args[0].toDouble()));
    });
    tsInstance->registerNative("mFloatLength", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0);
        if (args.size() < 2) return VMValue(args[0].toDouble());
        double val = args[0].toDouble();
        int len = args[1].toInt();
        if (len == 0) return VMValue((int32_t)val);
        char buf[64];
        snprintf(buf, sizeof(buf), "%.*f", len, val);
        return VMValue(atof(buf));
    });
    // mFormatFloat(value, "fmt") — printf-style number formatting for HUD/options
    // text (e.g. mFormatFloat(%ping, "%4.0f")). The format string comes from
    // scripts; %f consumes a double in varargs.
    tsInstance->registerNative("mFormatFloat", [](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue("0") : VMValue(args[0].toString());
        double v = args[0].toDouble();
        std::string fmt = args[1].toString();
        char buf[128];
        snprintf(buf, sizeof(buf), fmt.c_str(), v);
        return VMValue(buf);
    });
    tsInstance->registerNative("getRandom", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue((double)rand() / RAND_MAX);
        int64_t from = 0;
        int64_t to = args[0].toInt();
        if (args.size() > 1) {
            from = args[0].toInt();
            to = args[1].toInt();
        }
        if (from > to) std::swap(from, to);
        if (from == to) return VMValue((int32_t)from);
        const uint64_t span = (uint64_t)(to - from) + 1u;
        return VMValue((int32_t)(from + (int64_t)((uint64_t)rand() % span)));
    });
    tsInstance->registerNative("getMax", [](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue(0.0) : args[0];
        return VMValue(std::max(args[0].toDouble(), args[1].toDouble()));
    });
    tsInstance->registerNative("getMin", [](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue(0.0) : args[0];
        return VMValue(std::min(args[0].toDouble(), args[1].toDouble()));
    });

    // Vector math functions
    auto parseVecStrict = [](const std::string& s, std::array<double, 3>& v) -> bool {
        const char* cursor = s.c_str();
        char* end = nullptr;
        for (double& component : v) {
            while (*cursor && std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
            component = std::strtod(cursor, &end);
            if (end == cursor || !std::isfinite(component)) return false;
            cursor = end;
        }
        while (*cursor && std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
        if (*cursor != '\0') return false;
        return true;
    };
    auto parseVec = [parseVecStrict](const std::string& s) -> std::array<double, 3> {
        std::array<double, 3> v = {0, 0, 0};
        if (!parseVecStrict(s, v)) return {0, 0, 0};
        return v;
    };
    auto fmtVec = [](double x, double y, double z) -> std::string {
        char buf[128];
        snprintf(buf, sizeof(buf), "%g %g %g", x, y, z);
        return buf;
    };
    tsInstance->registerNative("setWindVelocity", [parseVecStrict](const auto& args) -> VMValue {
        if (args.size() != 1) return VMValue(0);
        std::array<double, 3> v{};
        if (!parseVecStrict(args[0].toString(), v)) return VMValue(0);
        setTorchWindVelocity(Math::torquePointToYUp({(float)v[0], (float)v[1], (float)v[2]}));
        return VMValue(1);
    });
    tsInstance->registerNative("getWindVelocity", [fmtVec](const auto&) -> VMValue {
        const Point3F wind = torchWindVelocityToTorque();
        return VMValue(fmtVec(wind.x, wind.y, wind.z));
    });
    tsInstance->registerNative("VectorNormalize", [parseVec, fmtVec](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("0 0 0");
        auto v = parseVec(args[0].toString());
        double len = sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
        if (len > 0 && std::isfinite(len)) {
            v[0] /= len; v[1] /= len; v[2] /= len;
        } else {
            v = {0, 0, 0};
        }
        return VMValue(fmtVec(v[0], v[1], v[2]));
    });
    tsInstance->registerNative("VectorScale", [parseVec, fmtVec](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue("0 0 0") : args[0];
        auto v = parseVec(args[0].toString());
        double s = args[1].toDouble();
        return VMValue(fmtVec(v[0]*s, v[1]*s, v[2]*s));
    });
    // getBoxCenter (math/mathTypes.cc): "minx miny minz maxx maxy maxz".
    tsInstance->registerNative("getBoxCenter", [](const auto& args) -> VMValue {
        float b[6] = {0, 0, 0, 0, 0, 0};
        if (!args.empty())
            std::sscanf(args[0].toString().c_str(), "%f %f %f %f %f %f", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g", (b[0] + b[3]) * 0.5f, (b[1] + b[4]) * 0.5f,
                      (b[2] + b[5]) * 0.5f);
        return VMValue(buffer);
    });
    tsInstance->registerNative("VectorAdd", [parseVec, fmtVec](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue("0 0 0") : args[0];
        auto a = parseVec(args[0].toString());
        auto b = parseVec(args[1].toString());
        return VMValue(fmtVec(a[0]+b[0], a[1]+b[1], a[2]+b[2]));
    });
    tsInstance->registerNative("VectorSub", [parseVec, fmtVec](const auto& args) -> VMValue {
        if (args.size() < 2) return args.empty() ? VMValue("0 0 0") : args[0];
        auto a = parseVec(args[0].toString());
        auto b = parseVec(args[1].toString());
        return VMValue(fmtVec(a[0]-b[0], a[1]-b[1], a[2]-b[2]));
    });
    tsInstance->registerNative("VectorDot", [parseVec](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0.0);
        auto a = parseVec(args[0].toString());
        auto b = parseVec(args[1].toString());
        return VMValue(a[0]*b[0] + a[1]*b[1] + a[2]*b[2]);
    });
    tsInstance->registerNative("VectorCross", [parseVec, fmtVec](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("0 0 0");
        auto a = parseVec(args[0].toString());
        auto b = parseVec(args[1].toString());
        return VMValue(fmtVec(a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]));
    });
    tsInstance->registerNative("VectorDist", [parseVec](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0.0);
        auto a = parseVec(args[0].toString());
        auto b = parseVec(args[1].toString());
        double dx = a[0]-b[0], dy = a[1]-b[1], dz = a[2]-b[2];
        return VMValue(sqrt(dx*dx + dy*dy + dz*dz));
    });

    // Register native functions for DSO VM
    vmInstance->registerNativeFunction("echo", [](const auto& args) {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        Console::instance().printf(LogLevel::Info, "%s", msg.c_str());
        return VMValue();
    });

    vmInstance->registerNativeFunction("warn", [](const auto& args) {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        Console::instance().printf(LogLevel::Warn, "%s", msg.c_str());
        return VMValue();
    });

    vmInstance->registerNativeFunction("error", [](const auto& args) {
        std::string msg;
        for (auto& a : args) {
            if (!msg.empty()) msg += " ";
            msg += a.toString();
        }
        Console::instance().printf(LogLevel::Error, "%s", msg.c_str());
        return VMValue();
    });

    vmInstance->registerNativeFunction("setFogDistance", setScriptFogDistance);
    vmInstance->registerNativeFunction("setFogDensity", setScriptFogDensity);
    vmInstance->registerNativeFunction("setFogColor", setScriptFogColor);
    vmInstance->registerNativeFunction("setFogTransition", setScriptFogTransition);
    vmInstance->registerNativeFunction("setSkyColor", setScriptSkyColor);
    vmInstance->registerNativeFunction("setSkyMaterial", setScriptSkyMaterialList);
    vmInstance->registerNativeFunction("setSkyMaterialList", setScriptSkyMaterialList);
    vmInstance->registerNativeFunction("setSunDirection", setScriptSunDirection);
    vmInstance->registerNativeFunction("setSunColor", setScriptSunColor);
    vmInstance->registerNativeFunction("setSunAmbient", setScriptSunAmbient);
    vmInstance->registerNativeFunction("setPrecipitation", setScriptPrecipitation);
    vmInstance->registerNativeFunction("setPrecipitationEnabled", setScriptPrecipitationEnabled);
    vmInstance->registerNativeFunction("setPrecipitationType", setScriptPrecipitationType);
    vmInstance->registerNativeFunction("setPrecipitationWind", setScriptPrecipitationWind);
    vmInstance->registerNativeFunction("setPrecipitationBox", setScriptPrecipitationBox);
    vmInstance->registerNativeFunction("setLightning", setScriptLightning);
    vmInstance->registerNativeFunction("strikeLightning", strikeScriptLightning);
    vmInstance->registerNativeFunction("Lightning::strike", strikeScriptLightning);
    vmInstance->registerNativeFunction("MissionCleanup", [](const auto&) -> VMValue {
        clearScriptMissionState();
        Engine::instance().game().world().cleanupMission();
        return VMValue(1);
    });
    vmInstance->registerNativeFunction("setWaterLevel", setScriptWaterLevel);
    vmInstance->registerNativeFunction("setWaterType", setScriptWaterType);
    vmInstance->registerNativeFunction("setLiquidType", setScriptWaterType);
    vmInstance->registerNativeFunction("setWaterOpacity", setScriptWaterOpacity);
    vmInstance->registerNativeFunction("setWaterColor", setScriptWaterColor);
    vmInstance->registerNativeFunction("WaterBlock::setWaterLevel", setScriptWaterLevel);
    vmInstance->registerNativeFunction("WaterBlock::setWaterType", setScriptWaterType);
    vmInstance->registerNativeFunction("WaterBlock::setLiquidType", setScriptWaterType);
    vmInstance->registerNativeFunction("WaterBlock::setWaterOpacity", setScriptWaterOpacity);
    vmInstance->registerNativeFunction("WaterBlock::setOpacity", setScriptWaterOpacity);
    vmInstance->registerNativeFunction("WaterBlock::setWaterColor", setScriptWaterColor);
    vmInstance->registerNativeFunction("WaterBlock::setColor", setScriptWaterColor);

    vmInstance->registerNativeFunction("strLen", [](const auto& args) {
        if (args.empty()) return VMValue(0);
        return VMValue((int32_t)args[0].toString().size());
    });

    vmInstance->registerNativeFunction("strCmp", [](const auto& args) {
        if (args.size() < 2) return VMValue(-1);
        int cmp = strcmp(args[0].toString().c_str(), args[1].toString().c_str());
        return VMValue(cmp);
    });

    vmInstance->registerNativeFunction("strStr", [](const auto& args) {
        if (args.size() < 2) return VMValue(-1);
        auto pos = args[0].toString().find(args[1].toString());
        return VMValue(pos != std::string::npos ? (int32_t)pos : -1);
    });

    vmInstance->registerNativeFunction("getSubStr", [](const auto& args) {
        if (args.size() < 3) return VMValue("");
        auto s = args[0].toString();
        int start = args[1].toInt();
        int count = args[2].toInt();
        if (start < 0 || start >= (int)s.size() || count <= 0) return VMValue("");
        return VMValue(s.substr(start, count));
    });

    vmInstance->registerNativeFunction("strCat", [](const auto& args) {
        std::string result;
        for (auto& a : args) result += a.toString();
        return VMValue(result);
    });

    vmInstance->registerNativeFunction("getWords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        const int first = args.size() > 1 ? std::max(0, args[1].toInt()) : 0;
        const int last = args.size() > 2 ? args[2].toInt() : INT_MAX;
        if (first >= (int)words.size() || last < first) return VMValue("");
        const int end = last == INT_MAX ? (int)words.size()
                                        : std::min((int)words.size(), last + 1);
        std::string result;
        for (int i = first; i < end; ++i) {
            if (!result.empty()) result += ' ';
            result += words[i];
        }
        return VMValue(result);
    });
    vmInstance->registerNativeFunction("getFields", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto fields = splitFields(args[0].toString());
        const int first = args.size() > 1 ? std::max(0, args[1].toInt()) : 0;
        const int last = args.size() > 2 ? args[2].toInt() : INT_MAX;
        if (first >= (int)fields.size() || last < first) return VMValue("");
        const int end = last == INT_MAX ? (int)fields.size()
                                        : std::min((int)fields.size(), last + 1);
        std::string result;
        for (int i = first; i < end; ++i) {
            if (!result.empty()) result += '\t';
            result += fields[i];
        }
        return VMValue(result);
    });
    vmInstance->registerNativeFunction("getWord", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        const int index = args.size() > 1 ? args[1].toInt() : 0;
        return index >= 0 && index < (int)words.size() ? VMValue(words[index]) : VMValue("");
    });
    vmInstance->registerNativeFunction("getWordCount", [](const auto& args) -> VMValue {
        return VMValue((int32_t)splitScriptWords(args.empty() ? "" : args[0].toString()).size());
    });
    vmInstance->registerNativeFunction("firstWord", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        return words.empty() ? VMValue("") : VMValue(words.front());
    });
    vmInstance->registerNativeFunction("setWord", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        std::string s = args[0].toString();
        const int index = args[1].toInt();
        const std::string value = args[2].toString();
        std::string result;
        int count = 0;
        size_t start = 0;
        bool inWord = false;
        for (size_t i = 0; i <= s.size(); ++i) {
            if (i == s.size() || s[i] == ' ' || s[i] == '\t') {
                if (inWord) {
                    result += count == index ? value : s.substr(start, i - start);
                    inWord = false;
                    ++count;
                }
                if (i < s.size()) result += s[i];
            } else if (!inWord) {
                inWord = true;
                start = i;
            }
        }
        if (index >= count) {
            if (!result.empty() && result.back() != ' ') result += ' ';
            result += value;
        }
        return VMValue(result);
    });
    vmInstance->registerNativeFunction("restWords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string s = args[0].toString();
        size_t pos = s.find_first_not_of(" \t");
        if (pos == std::string::npos) return VMValue("");
        pos = s.find_first_of(" \t", pos);
        if (pos == std::string::npos) return VMValue("");
        pos = s.find_first_not_of(" \t", pos);
        return pos == std::string::npos ? VMValue("") : VMValue(s.substr(pos));
    });
    vmInstance->registerNativeFunction("getFieldCount", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string s = args[0].toString();
        if (s.empty()) return VMValue(0);
        return VMValue((int32_t)(1 + std::count(s.begin(), s.end(), '\t')));
    });
    vmInstance->registerNativeFunction("strReplace", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        std::string result = args[0].toString();
        const std::string from = args[1].toString();
        const std::string to = args[2].toString();
        if (from.empty()) return VMValue(result);
        size_t pos = 0;
        while ((pos = result.find(from, pos)) != std::string::npos) {
            result.replace(pos, from.length(), to);
            pos += to.length();
        }
        return VMValue(result);
    });

    vmInstance->registerNativeFunction("stripChars", [](const auto& args) {
        if (args.size() < 2) return VMValue(args.empty() ? "" : args[0].toString());
        std::string s = args[0].toString();
        std::string chars = args[1].toString();
        s.erase(std::remove_if(s.begin(), s.end(), [&](char c) {
            return chars.find(c) != std::string::npos;
        }), s.end());
        return VMValue(s);
    });

    // ─── DTS shape loading functions for script compatibility ────
    vmInstance->registerNativeFunction("loadShape", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        if (name.empty()) return VMValue(0);

        auto& fs = Engine::instance().fs();
        DTSShape shape;
        shape.name = name;

        // Determine if it's an interior or shape
        bool isInterior = false;
        std::string lower = name;
        for (auto& c : lower) c = (char)tolower((unsigned char)c);
        if (lower.find(".dif") != std::string::npos) isInterior = true;
        shape.isInterior = isInterior;

        // Search for the file
        std::string dir = isInterior ? "interiors/" : "shapes/";
        std::vector<std::string> paths = {
            dir + name,
            dir + name + (isInterior ? ".dif" : ".dts"),
        };
        for (auto& p : paths) {
            auto data = fs.read(p.c_str());
            if (!data.empty()) {
                shape.load(data.data(), data.size());
                break;
            }
        }

        if (shape.loaded) {
            // Add to engine's shape cache (global)
            auto& ren = Engine::instance().renderer();
            ren.addShader(nullptr); // dummy to push shapes idea
            return VMValue(1);
        }
        return VMValue(0);
    });

    vmInstance->registerNativeFunction("getShapePath", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string name = args[0].toString();
        std::string lower = name;
        for (auto& c : lower) c = (char)tolower((unsigned char)c);
        bool isInterior = (lower.find(".dif") != std::string::npos);
        std::string dir = isInterior ? "interiors/" : "shapes/";
        return VMValue(dir + name);
    });

    vmInstance->registerNativeFunction("isShapeLoaded", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(1);
    });

    // GuiPlayerView::setModel(%shape, %skin) — called as %this.setModel(%shape, %skin)
    // Method dispatch puts objName as args[0], then script args
    vmInstance->registerNativeFunction("setmodel", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string objName = args[0].toString();
        std::string shape = args[1].toString();
        std::string skin = args.size() > 2 ? args[2].toString() : "";
        // Find the GUI control and store the shape/skin
        auto& gui = Engine::instance().guiRenderer();
        auto* ctl = gui.findControl(objName);
        if (ctl) {
            ctl->modelShape = shape;
            ctl->modelSkin = skin;
            ctl->modelYaw = 3.14159265f + 0.95f;
            ctl->modelPitch = 0.0f;
            Console::instance().printf(LogLevel::Info, "GuiPlayerView: setModel('%s', '%s') on '%s'", shape.c_str(), skin.c_str(), objName.c_str());
            return VMValue(1);
        }
        return VMValue(0);
    });
    vmInstance->registerNativeFunction("setseq", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString())) {
            ctl->modelSequence = std::clamp(args[1].toInt(), -1, 6);
            ctl->modelAnimTime = 0.0f;
            return VMValue(1);
        }
        return VMValue(0);
    });

    // GuiPlayerView::update() — just a no-op trigger; setModel does the work
    // The T2 script defines GMW_PlayerModel::update() which calls setModel internally

    // DSO script compatibility stubs
    vmInstance->registerNativeFunction("t2csri_glue_initChecks", [](const auto&) { return VMValue(1); });
    vmInstance->registerNativeFunction("Base64_CreateArray", [](const auto&) { return VMValue(""); });
    vmInstance->registerNativeFunction("DecToHex", [](const auto& args) {
        if (args.empty()) return VMValue("0");
        char buf[32]; snprintf(buf, sizeof(buf), "%X", args[0].toInt());
        return VMValue(buf);
    });
    vmInstance->registerNativeFunction("DecToBin", [](const auto& args) {
        return VMValue(ScriptConversionParity::decToBin(
            args.empty() ? 0 : args[0].toInt()));
    });
    vmInstance->registerNativeFunction("BinToDec", [](const auto& args) {
        return VMValue(ScriptConversionParity::binToDec(
            args.empty() ? std::string() : args[0].toString()));
    });

    // T2 compatibility stubs (functions called by startup scripts)
    auto initializeAudioFromPrefs = [](AudioSystem& audio) {
        auto& console = Console::instance();
        const std::string output = console.getStringVariable("$pref::Audio::OutputDevice", "");
        const std::string input = console.getStringVariable("$pref::Audio::InputDevice", "");
        if (audio.isInitialized()) audio.setOutputDevice(output);
        else audio.config().outputDevice = output;
        if (audio.isInitialized()) audio.setInputDevice(input);
        else audio.config().inputDevice = input;
        audio.setMicrophoneGain(console.getFloatVariable("$pref::Audio::MicrophoneGain", 1.0f));
        audio.setMicrophoneGate(console.getFloatVariable("$pref::Audio::MicrophoneGate", 0.0f));
        const float boost = console.getFloatVariable("$pref::Audio::OutputBoost", 1.0f);
        const bool ok = audio.isInitialized() || audio.init();
        if (ok) audio.setOutputBoost(boost);
        return ok;
    };
    vmInstance->registerNativeFunction("audioSetDriver", [initializeAudioFromPrefs](const auto& args) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        // platformLinux/audio.cc: detect() lists the one OpenAL driver,
        // "None"; setDriver maps "default" to it and rejects other names.
        auto& audio = Engine::instance().audio();
        const std::string driver = args.empty() ? "" : args[0].toString();
        if (driver.empty() || strcasecmp(driver.c_str(), "none") == 0 ||
            strcasecmp(driver.c_str(), "default") == 0) {
            const bool ok = initializeAudioFromPrefs(audio);
            if (ok) Console::instance().setVariable("Audio::activeDriver", "None");
            return VMValue(ok ? 1 : 0);
        }
        Console::instance().printf(LogLevel::Error, "Unknown OpenAL audio driver '%s'", driver.c_str());
        return VMValue(0);
#endif
    });
    vmInstance->registerNativeFunction("audioDetect", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().isInitialized() ? 1 : 0);
    });
    vmInstance->registerNativeFunction("startAudio", [initializeAudioFromPrefs](const auto&) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        auto& audio = Engine::instance().audio();
        return VMValue(initializeAudioFromPrefs(audio) ? 1 : 0);
#endif
    });
    // Render/settings stubs that store values
    auto prefVM = [&](const char* name, const char* prefKey) {
        vmInstance->registerNativeFunction(name, [prefKey](const auto& args) {
            if (!args.empty()) Console::instance().setVariable(prefKey, args[0].toString().c_str());
            return VMValue(1);
        });
    };
    prefVM("setZoomSpeed", "$pref::zoomSpeed");
    prefVM("setShadowDetailLevel", "$pref::shadowDetail");
    prefVM("setOpenGLTextureCompressionHint", "$pref::OpenGL::textureCompressionHint");
    prefVM("setOpenGLSkyMipReduction", "$pref::OpenGL::skyMipReduction");
    prefVM("setOpenGLMipReduction", "$pref::OpenGL::mipReduction");
    prefVM("setOpenGLInteriorMipReduction", "$pref::OpenGL::interiorMipReduction");
    prefVM("setOpenGLAnisotropy", "$pref::OpenGL::anisotropy");
    prefVM("setLogMode", "$pref::logMode");
    prefVM("enableWinConsole", "$pref::winConsole");
    prefVM("setDefaultFov", "$pref::defaultFov");

    // Also register these on tsInstance so the TorqueScript interpreter can find them
    tsInstance->registerNative("audioSetDriver", [initializeAudioFromPrefs](const auto& args) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        // platformLinux/audio.cc: detect() lists the one OpenAL driver,
        // "None"; setDriver maps "default" to it and rejects other names.
        auto& audio = Engine::instance().audio();
        const std::string driver = args.empty() ? "" : args[0].toString();
        if (driver.empty() || strcasecmp(driver.c_str(), "none") == 0 ||
            strcasecmp(driver.c_str(), "default") == 0) {
            const bool ok = initializeAudioFromPrefs(audio);
            if (ok) Console::instance().setVariable("Audio::activeDriver", "None");
            return VMValue(ok ? 1 : 0);
        }
        Console::instance().printf(LogLevel::Error, "Unknown OpenAL audio driver '%s'", driver.c_str());
        return VMValue(0);
#endif
    });
    tsInstance->registerNative("audioDetect", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().isInitialized() ? 1 : 0);
    });
    tsInstance->registerNative("startAudio", [initializeAudioFromPrefs](const auto&) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        auto& audio = Engine::instance().audio();
        return VMValue(initializeAudioFromPrefs(audio) ? 1 : 0);
#endif
    });
    auto prefTS = [&](const char* name, const char* prefKey) {
        tsInstance->registerNative(name, [prefKey](const auto& args) {
            if (!args.empty()) Console::instance().setVariable(prefKey, args[0].toString().c_str());
            return VMValue(1);
        });
    };
    prefTS("setZoomSpeed", "$pref::zoomSpeed");
    prefTS("setShadowDetailLevel", "$pref::shadowDetail");
    prefTS("setOpenGLTextureCompressionHint", "$pref::OpenGL::textureCompressionHint");
    prefTS("setOpenGLSkyMipReduction", "$pref::OpenGL::skyMipReduction");
    prefTS("setOpenGLMipReduction", "$pref::OpenGL::mipReduction");
    prefTS("setOpenGLInteriorMipReduction", "$pref::OpenGL::interiorMipReduction");
    prefTS("setOpenGLAnisotropy", "$pref::OpenGL::anisotropy");
    prefTS("setLogMode", "$pref::logMode");
    prefTS("enableWinConsole", "$pref::winConsole");
    prefTS("setDefaultFov", "$pref::defaultFov");

    // GUI Canvas methods (called as Canvas.pushDialog() etc.)
    // These are registered globally so the dot-notation lookup finds them
    // canvas.pushDialog(ctrl[, layer]).
    tsInstance->registerNative("pushDialog", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            std::string name = args.size() >= 2 ? args[1].toString() : args[0].toString();
            const int layer = args.size() >= 3 ? std::atoi(args[2].toString().c_str()) : 0;
            if (!name.empty()) {
                auto& gui = Engine::instance().guiRenderer();
                // A dialog the script already declared is not read from its stock .gui file: the control
                // tree only picks a script object up on its next refresh, which can be after this call.
                if (!gui.findControl(name) && !ScriptEngine::instance().findObject(name.c_str())) {
                    std::string path = "gui/" + name + ".gui";
                    auto data = Engine::instance().fs().read(path.c_str());
                    if (!data.empty()) {
                        auto* ts = Engine::instance().script().ts();
                        if (ts) {
                            ts->executeNested(std::string((const char*)data.data(), data.size()), path);
                            gui.refresh();
                        }
                    }
                }
                gui.pushDialog(name, layer);
            }
        }
        return VMValue(1);
    });
    // canvas.popDialog([ctrl]): that dialog, else the top one.
    tsInstance->registerNative("popDialog", [](const auto& args) -> VMValue {
        if (args.size() >= 2) Engine::instance().guiRenderer().popDialog(args[1].toString());
        else Engine::instance().guiRenderer().popTopDialog();
        return VMValue(1);
    });
    // canvas.popLayer([layer]): the top dialog of the layer (0 by default).
    tsInstance->registerNative("GuiCanvas::popLayer", [](const auto& args) -> VMValue {
        Engine::instance().guiRenderer().popLayer(args.size() >= 2 ? std::atoi(args[1].toString().c_str()) : 0);
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::reset", [](const auto&) -> VMValue {
        // Retail GuiCanvas::reset only discards update regions; the native
        // renderer redraws continuously, so no dialog-stack mutation is needed.
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::repaint", [](const auto&) -> VMValue {
        // GuiCanvas::repaint calls paint synchronously. During normal script
        // execution the platform GL context is current, so render the canvas
        // immediately instead of waiting for the next frame-loop paint.
        if (Engine::instance().hasPlatform()&&Engine::instance().hasRenderer()&&
            Engine::instance().renderer().isInitialized()&&Engine::instance().hasGame())
            Engine::instance().guiRenderer().render();
        return VMValue("");
    });
    // canvas.renderFront(bool): draw straight to the front buffer, unswapped.
    tsInstance->registerNative("GuiCanvas::renderFront", [](const auto& args) -> VMValue {
        const std::string v = args.size() >= 2 ? args[1].toString() : std::string();
        if (Engine::instance().hasPlatform())
            Engine::instance().platform().setRenderFront(
                strcasecmp(v.c_str(), "true") == 0 || std::atof(v.c_str()) != 0.0);
        return VMValue("");
    });

    // GuiPlayerView::setModel(%shape, %skin) — also register on TS interpreter
    // so .cs scripts (which run through tsInstance, not vmInstance) can call it
    tsInstance->registerNative("setmodel", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string objName = args[0].toString();
        std::string shape = args[1].toString();
        std::string skin = args.size() > 2 ? args[2].toString() : "";
        auto& gui = Engine::instance().guiRenderer();
        auto* ctl = gui.findControl(objName);
        if (ctl) {
            ctl->modelShape = shape;
            ctl->modelSkin = skin;
            ctl->modelYaw = 3.14159265f + 0.95f;
            ctl->modelPitch = 0.0f;
            Console::instance().printf(LogLevel::Info, "GuiPlayerView: setModel('%s', '%s') on '%s'", shape.c_str(), skin.c_str(), objName.c_str());
            return VMValue(1);
        }
        return VMValue(0);
    });
    tsInstance->registerNative("setseq", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString())) {
            ctl->modelSequence = std::clamp(args[1].toInt(), -1, 6);
            ctl->modelAnimTime = 0.0f;
            return VMValue(1);
        }
        return VMValue(0);
    });
    // Mark a GUI control as persistent so setContent preserves it across panel swaps

    // Console functions used by ConsoleDlg.gui (ToggleConsole / ConsoleEntry::eval)
    tsInstance->registerNative("activateKeyboard", [](const auto&) -> VMValue {
        Engine::instance().platform().startTextInput();
        return VMValue(1);
    });
    tsInstance->registerNative("deactivateKeyboard", [](const auto&) -> VMValue {
        Engine::instance().platform().stopTextInput();
        return VMValue(1);
    });
    tsInstance->registerNative("eval", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            std::string code = args[0].toString();
            auto* ts = ScriptEngine::instance().ts();
            if (ts) ts->execute(code, "eval");
        }
        return VMValue(1);
    });
    // Console history
    // GuiCanvas cursor commands (the shipped GuiCanvas): showCursor /
    // hideCursor draw or hide the software cursor, cursorOn / cursorOff turn
    // it on, setCursor names the default GuiCursor.
    auto canvasGui = []() -> GuiRenderer* {
        return Engine::instance().hasGuiRenderer() ? &Engine::instance().guiRenderer() : nullptr;
    };
    tsInstance->registerNative("showCursor", [canvasGui](const auto&) -> VMValue {
        if (auto* gui = canvasGui()) gui->setShowCursor(true);
        return VMValue("");
    });
    tsInstance->registerNative("hideCursor", [canvasGui](const auto&) -> VMValue {
        if (auto* gui = canvasGui()) gui->setShowCursor(false);
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::cursorOn", [canvasGui](const auto&) -> VMValue {
        if (auto* gui = canvasGui()) gui->setCursorOn(true);
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::cursorOff", [canvasGui](const auto&) -> VMValue {
        if (auto* gui = canvasGui()) gui->setCursorOn(false);
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::isCursorOn", [canvasGui](const auto&) -> VMValue {
        auto* gui = canvasGui();
        return VMValue(gui && gui->isCursorOn() ? 1 : 0);
    });
    registerCommanderNatives(*tsInstance);
    tsInstance->registerNative("GuiCanvas::updateCursorState", [canvasGui](const auto&) -> VMValue {
        if (auto* gui = canvasGui()) gui->updateCursorState();
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::setCursor", [canvasGui](const auto& args) -> VMValue {
        const std::string name = args.size() > 1 ? args[1].toString() : std::string();
        std::string key;
        if (!name.empty()) {
            ScriptObject* cursor = ScriptEngine::instance().findObject(name.c_str());
            if (!cursor || !EngineClasses::isA(cursor->className, "GuiCursor")) {
                Console::instance().printf(LogLevel::Info, "%s is not a valid cursor.", name.c_str());
                return VMValue("");
            }
            key = ScriptEngine::instance().objectKey(cursor);
        }
        if (auto* gui = canvasGui()) gui->setDefaultCursor(key);
        return VMValue("");
    });
    tsInstance->registerNative("GuiCanvas::getCursorPos", [](const auto&) -> VMValue {
        if (!Engine::instance().hasGuiRenderer()||!Engine::instance().hasPlatform()) return VMValue("0 0");
        auto& plat = Engine::instance().platform();
        int x = 0, y = 0;
        Engine::instance().guiRenderer().mapMouse(plat.input().mouseX, plat.input().mouseY, x, y);
        return VMValue(std::to_string(x) + " " + std::to_string(y));
    });
    tsInstance->registerNative("GuiCanvas::setCursorPos", [](const auto& args) -> VMValue {
        int x = 0, y = 0;
        if (args.size() > 2) {
            x = std::atoi(args[1].toString().c_str());
            y = std::atoi(args[2].toString().c_str());
        } else if (args.size() > 1) {
            std::sscanf(args[1].toString().c_str(), "%d %d", &x, &y);
        }
        if (!Engine::instance().hasPlatform()) return VMValue("");
        auto& platform=Engine::instance().platform();
        if (!Engine::instance().hasGuiRenderer()) {
            platform.setMousePos(x,y);
            return VMValue("");
        }
        const GuiViewport viewport=guiViewport(platform.drawableWidth(),platform.drawableHeight(),
                                                (float)platform.width(),(float)platform.height());
        const float logicalX=std::clamp((float)x,0.0f,std::max(0.0f,viewport.logicalWidth-1.0f));
        const float logicalY=std::clamp((float)y,0.0f,std::max(0.0f,viewport.logicalHeight-1.0f));
        float pixelX=0.0f,pixelY=0.0f;
        if (guiLogicalToPhysical(viewport,logicalX,logicalY,pixelX,pixelY)) {
            const int windowX=(int)std::lround(pixelX*platform.width()/std::max(1,platform.drawableWidth()));
            const int windowY=(int)std::lround(pixelY*platform.height()/std::max(1,platform.drawableHeight()));
            platform.setMousePos(windowX,windowY);
        }
        return VMValue("");
    });
    tsInstance->registerNative("enableMouse", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().platform().enableMouse() ? 1 : 0);
    });
    tsInstance->registerNative("disableMouse", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().platform().disableMouse() ? 1 : 0);
    });
    vmInstance->registerNativeFunction("enableMouse", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().platform().enableMouse() ? 1 : 0);
    });
    vmInstance->registerNativeFunction("disableMouse", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().platform().disableMouse() ? 1 : 0);
    });
    tsInstance->registerNative("setContent", [](const auto& args) -> VMValue {
        // May be called directly: setContent("Gui") or as method: Canvas.setContent("Gui")
        // In method form args = ["Canvas", "Gui"], direct form args = ["Gui"]
        if (!args.empty()) {
            std::string name = args.back().toString();
            if (!name.empty()) {
                auto& gui = Engine::instance().guiRenderer();
                // A dialog the script already declared is not read from its stock .gui file: the control
                // tree only picks a script object up on its next refresh, which can be after this call.
                if (!gui.findControl(name) && !ScriptEngine::instance().findObject(name.c_str())) {
                    std::string path = "gui/" + name + ".gui";
                    auto data = Engine::instance().fs().read(path.c_str());
                    auto* ts = Engine::instance().script().ts();
                    if (!data.empty() && ts) {
                        ts->executeNested(std::string((const char*)data.data(), data.size()), path);
                        gui.refresh();
                    }
                }
                gui.setContent(name);
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("playGui", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            const std::string name = args.back().toString();
            if (!name.empty()) Engine::instance().guiRenderer().setContent(name);
        }
        return VMValue(1);
    });
    tsInstance->registerNative("Show", [](const auto& args) -> VMValue {
        if (!args.empty())
            if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString())) {
                ctl->visible = true;
                if (auto* obj = ctl->scriptObject())
                    obj->fields["visible"] = VMValue("1");
            }
        return VMValue(1);
    });
    tsInstance->registerNative("Hide", [](const auto& args) -> VMValue {
        if (!args.empty())
            if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString())) {
                ctl->visible = false;
                if (Engine::instance().guiRenderer().getFocused() == ctl)
                    Engine::instance().guiRenderer().makeFirstResponder(ctl->name, false);
                if (auto* obj = ctl->scriptObject())
                    obj->fields["visible"] = VMValue("0");
            }
        return VMValue(1);
    });
    tsInstance->registerNative("isActive", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        return VMValue(ctl && ctl->active ? 1 : 0);
    });
    tsInstance->registerNative("makeFirstResponder", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string name = args[0].toString();
        const bool focus = args.size() < 2 || args[1].toBool();
        return VMValue(Engine::instance().guiRenderer().makeFirstResponder(name, focus) ? 1 : 0);
    });

    // File operations needed by startup scripts
    tsInstance->registerNative("isFile", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& fs = Engine::instance().fs();
        const std::string path = args[0].toString();
        if (fs.fileExists(path.c_str())) return VMValue(1);
        // A compiled-only install ships name.cs.dso without name.cs; exec() runs it, so it is a file.
        if (!(path.size() > 4 && path.compare(path.size() - 4, 4, ".dso") == 0) &&
            fs.fileExists((path + ".dso").c_str())) return VMValue(1);
        const std::string outDir = Console::instance().getStringVariable("outputDir", "");
        const std::string modPath = Console::instance().getStringVariable("modPath", "base");
        return VMValue(!outDir.empty() && std::filesystem::is_regular_file(
            std::filesystem::path(outDir) / modPath / path));
    });
    // consoleFunctions.cc fileExt: from the last '.', dot included.
    tsInstance->registerNative("fileExt", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string path = args[0].toString();
        const size_t dot = path.find_last_of('.');
        return VMValue(dot == std::string::npos ? std::string() : path.substr(dot));
    });
    tsInstance->registerNative("getFileName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        std::string path = args[0].toString();
        auto slash = path.rfind('/');
        if (slash != std::string::npos) return VMValue(path.substr(slash + 1));
        return VMValue(path);
    });
    tsInstance->registerNative("getFileModifyTime", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue((int32_t)Engine::instance().fs().fileModifyTime(args[0].toString().c_str()));
    });

    // Schedule: store callback for later execution
    // schedule(time, refObject, command, args...): a function call that is
    // cancelled if refObject is deleted.
    tsInstance->registerNative("schedule", [](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            double delay = args[0].toDouble() / 1000.0; // ms to seconds
            std::vector<VMValue> callbackArgs(args.begin() + 3, args.end());
            return VMValue(ScriptEngine::instance().ts()->scheduleEvent(
                SimState::simTime(), delay, args[1].toString(),
                args[2].toString(), callbackArgs));
        }
        return VMValue(0);
    });
    // %obj.schedule(time, method, args...): SimObject::schedule.
    // The shipped SimObject::setPersistent(bool): the object's "persistent"
    // flag (0x200 in mFlags, the mission saver's), set from dAtob.
    // SimSet::isMember / bringToFront / pushToBack (console/simBase.cc).
    auto setMembers = [](ScriptObject* set) {
        std::vector<VMValue> members;
        const int count = set->internals["__childCount"].toInt();
        for (int i = 0; i < count; ++i) members.push_back(set->internals["__child" + std::to_string(i)]);
        return members;
    };
    auto storeMembers = [](ScriptObject* set, const std::vector<VMValue>& members) {
        for (size_t i = 0; i < members.size(); ++i) set->internals["__child" + std::to_string(i)] = members[i];
    };
    tsInstance->registerNative("SimSet::isMember", [setMembers](const auto& args) -> VMValue {
        auto& engine = ScriptEngine::instance();
        ScriptObject* set = args.empty() ? nullptr : engine.findObject(args[0].toString().c_str());
        ScriptObject* test = args.size() > 1 ? engine.findObject(args[1].toString().c_str()) : nullptr;
        if (!test) {
            Console::instance().printf(LogLevel::Info, "SimSet::isMember: %s is not an object.",
                                       args.size() > 1 ? args[1].toString().c_str() : "");
            return VMValue(0);
        }
        if (!set) return VMValue(0);
        for (const auto& member : setMembers(set))
            if (engine.findObject(member.toString().c_str()) == test) return VMValue(1);
        return VMValue(0);
    });
    auto moveMember = [setMembers, storeMembers](const auto& args, bool toFront) -> VMValue {
        auto& engine = ScriptEngine::instance();
        ScriptObject* set = args.empty() ? nullptr : engine.findObject(args[0].toString().c_str());
        ScriptObject* object = args.size() > 1 ? engine.findObject(args[1].toString().c_str()) : nullptr;
        if (!set || !object) return VMValue("");
        auto members = setMembers(set);
        for (size_t i = 0; i < members.size(); ++i)
            if (engine.findObject(members[i].toString().c_str()) == object) {
                const VMValue key = members[i];
                members.erase(members.begin() + (long)i);
                if (toFront) members.insert(members.begin(), key);
                else members.push_back(key);
                storeMembers(set, members);
                break;
            }
        return VMValue("");
    };
    tsInstance->registerNative("SimSet::bringToFront", [moveMember](const auto& args) { return moveMember(args, true); });
    tsInstance->registerNative("SimSet::pushToBack", [moveMember](const auto& args) { return moveMember(args, false); });
    // SimObject::setName: assignName.
    tsInstance->registerNative("SimObject::setName", [](const auto& args) -> VMValue {
        auto& engine = ScriptEngine::instance();
        if (ScriptObject* object = args.empty() ? nullptr : engine.findObject(args[0].toString().c_str()))
            engine.setObjectName(object, args.size() > 1 ? args[1].toString() : std::string());
        return VMValue("");
    });
    // SceneObject::getForwardVector: the transform's y column.
    tsInstance->registerNative("SceneObject::getForwardVector", [](const auto& args) -> VMValue {
        ScriptObject* object = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
        auto* scene = object ? dynamic_cast<SceneObject*>(object->engine.get()) : nullptr;
        if (!scene) return VMValue("0 1 0");
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g", scene->transform[1], scene->transform[5], scene->transform[9]);
        return VMValue(buffer);
    });
    tsInstance->registerNative("SimObject::setPersistent", [](const auto& args) -> VMValue {
        if (ScriptObject* object = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str()))
            object->internals["__persistent"] = VMValue(args.size() > 1 && args[1].toBool() ? 1 : 0);
        return VMValue("");
    });
    tsInstance->registerNative("SimObject::schedule", [](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            double delay = args[1].toDouble() / 1000.0;
            std::vector<VMValue> callbackArgs(args.begin() + 3, args.end());
            return VMValue(ScriptEngine::instance().ts()->scheduleEvent(
                SimState::simTime(), delay, args[0].toString(),
                args[2].toString(), callbackArgs, true));
        }
        return VMValue(0);
    });
    tsInstance->registerNative("deleteNotify", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        // Method dispatch supplies the target as %this and the listener as
        // the first explicit argument: target.deleteNotify(listener).
        auto* target = ScriptEngine::instance().findObject(args[0].toString().c_str());
        auto* listener = ScriptEngine::instance().findObject(args[1].toString().c_str());
        return VMValue(ScriptEngine::instance().addDeleteNotify(listener, target) ? 1 : 0);
    });
    tsInstance->registerNative("clearNotify", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* target = ScriptEngine::instance().findObject(args[0].toString().c_str());
        auto* listener = ScriptEngine::instance().findObject(args[1].toString().c_str());
        return VMValue(ScriptEngine::instance().clearDeleteNotify(listener, target) ? 1 : 0);
    });
    tsInstance->registerNative("isEventPending", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(ScriptEngine::instance().ts()->isEventPending(args[0].toInt()) ? 1 : 0);
    });

    // File search for .gui discovery
    {
        static std::vector<std::string> s_fileList;
        static size_t s_fileIdx = 0;
        tsInstance->registerNative("findFirstFile", [](const auto& args) -> VMValue {
            s_fileList.clear();
            s_fileIdx = 0;
            if (args.empty()) return VMValue("");
            std::string pattern = args[0].toString();
            Engine::instance().fs().listFiles(pattern.c_str(), s_fileList);
            // Compiled-only installs (the demo) hold name.cs.dso / name.gui.dso: a search for a
            // script pattern also finds those, reported under the source name exec() resolves.
            if (pattern.size() < 4 || pattern.compare(pattern.size() - 4, 4, ".dso") != 0) {
                std::vector<std::string> compiled;
                Engine::instance().fs().listFiles((pattern + ".dso").c_str(), compiled);
                for (const auto& f : compiled) {
                    // Do not promote a Torch function-body cache into a script.
                    if (!isLegacyTorchSourceCache(Engine::instance().fs().read(f.c_str())))
                        s_fileList.push_back(f.substr(0, f.size() - 4));
                }
            }
            const std::string outDir = Console::instance().getStringVariable("outputDir", "");
            const std::string modPath = Console::instance().getStringVariable("modPath", "base");
            if (!outDir.empty()) {
                const std::filesystem::path root = std::filesystem::path(outDir) / modPath;
                std::error_code ec;
                if (std::filesystem::exists(root, ec)) {
                    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
                        if (!entry.is_regular_file()) continue;
                        const auto relative = std::filesystem::relative(entry.path(), root, ec).generic_string();
                        if (!ec && fnmatch(pattern.c_str(), relative.c_str(), FNM_PATHNAME) == 0)
                            s_fileList.push_back(relative);
                    }
                }
            }
            Console::instance().printf(LogLevel::Debug, "findFirstFile(\"%s\"): found %zu files, first=\"%s\"", pattern.c_str(), s_fileList.size(), s_fileList.empty() ? "" : s_fileList[0].c_str());
            // Sort to match T2 behavior
            std::sort(s_fileList.begin(), s_fileList.end());
            s_fileList.erase(std::unique(s_fileList.begin(), s_fileList.end()), s_fileList.end());
            return s_fileList.empty() ? VMValue("") : VMValue(s_fileList[0]);
        });
        tsInstance->registerNative("findNextFile", [](const auto&) -> VMValue {
            s_fileIdx++;
            return s_fileIdx < s_fileList.size() ? VMValue(s_fileList[s_fileIdx]) : VMValue("");
        });
    }

    tsInstance->registerNative("export", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string pattern = args[0].toString();
        std::string filePath = args[1].toString();
        // T2 passes false/true as STRINGS — toBool() treats any non-empty
        // string (including "False") as true, which made every export APPEND,
        // piling up contradictory pref blocks that fought on next load.
        bool append = false;
        if (args.size() > 2) {
            std::string a = args[2].toString();
            for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
            append = (a == "true" || a == "1");
        }
        // Build full path in outputDir
        std::string outDir = Console::instance().getStringVariable("outputDir", "");
        if (outDir.empty()) return VMValue(0);
        std::string modPath = Console::instance().getStringVariable("modPath", "base");
        // export always writes to modPath (not base) — output goes to active mod
        std::string fullPath = outDir + "/" + modPath + "/" + filePath;
        // Create parent directory
        auto slash = fullPath.rfind('/');
        if (slash != std::string::npos) {
            std::string dir = fullPath.substr(0, slash);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
        }
        if (fullPath.find("ClientPrefs") != std::string::npos && !clientPrefsExportAllowed()) {
            Console::instance().printf(LogLevel::Info,
                "export: skipping ClientPrefs write (no init script loaded prefs)");
            return VMValue(1);
        }
        FILE* f = fopen(fullPath.c_str(), append ? "a" : "w");
        if (!f) return VMValue(0);
        // Match and write: simple glob pattern with * suffix matching
        // Chop trailing * for prefix match
        std::string prefix = pattern;
        bool prefixMatch = false;
        if (!prefix.empty() && prefix.back() == '*') {
            prefix.pop_back();
            prefixMatch = true;
        }
        Console::instance().forEach([&](const char* name, const Console::ConsoleItem& item) {
            if (item.type != Console::ConsoleItem::Variable) return;
            bool match = prefixMatch
                ? strncasecmp(name, prefix.c_str(), prefix.size()) == 0
                : strcasecmp(name, prefix.c_str()) == 0;
            if (match) {
                fprintf(f, "%s = \"%s\";\n", name, item.value.c_str());
            }
        });
        fclose(f);
        return VMValue(1);
    });

    // exec() - load and execute from modpath, with base fallback
    tsInstance->registerNative("exec", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string execPath = args[0].toString();
        std::string logicalPath = execPath;
        std::replace(logicalPath.begin(), logicalPath.end(), '\\', '/');
        const bool preferenceFile = logicalPath.size() >= 6 &&
            strncasecmp(logicalPath.c_str(), "prefs/", 6) == 0;
        const bool startupOverride = strcasecmp(logicalPath.c_str(), "autoexec.cs") == 0 ||
            strcasecmp(logicalPath.c_str(), "autojournal.cs") == 0;
        const bool optional = preferenceFile || startupOverride ||
            (args.size() > 1 && args[1].toBool());
        auto& fs = Engine::instance().fs();
        // Try bare path first
        auto data = fs.read(execPath.c_str());
        if (data.empty()) data = fs.read(("base/" + execPath).c_str());
        if (data.empty()) data = fs.read(("scripts/" + execPath).c_str());
        // Preferences are exported outside the game data search paths. Resolve
        // them through the active output/mod root after defaults have loaded,
        // preserving the stock script execution order.
        if (data.empty()) {
            std::string outDir = Console::instance().getStringVariable("outputDir", "");
            std::string modPath = Console::instance().getStringVariable("modPath", "base");
            std::filesystem::path current = std::filesystem::path(outDir) / modPath;
            std::string component;
            std::stringstream parts(execPath);
            while (std::getline(parts, component, '/') && !component.empty()) {
                std::filesystem::path match;
                std::error_code ec;
                for (const auto& entry : std::filesystem::directory_iterator(current, ec)) {
                    std::string name = entry.path().filename().string();
                    std::string wanted = component;
                    for (char& c : name) c = (char)std::tolower((unsigned char)c);
                    for (char& c : wanted) c = (char)std::tolower((unsigned char)c);
                    if (name == wanted) { match = entry.path(); break; }
                }
                if (match.empty()) { current.clear(); break; }
                current = match;
            }
            if (!current.empty()) {
                std::ifstream pref(current);
                if (pref) data.assign(std::istreambuf_iterator<char>(pref),
                                      std::istreambuf_iterator<char>());
            }
        }
        if (!data.empty()) {
            std::string src((const char*)data.data(), data.size());
            if (strcasecmp(logicalPath.c_str(), "scripts/recordings.cs") == 0 ||
                strcasecmp(logicalPath.c_str(), "base/scripts/recordings.cs") == 0 ||
                strcasecmp(logicalPath.c_str(), "recordings.cs") == 0) {
                // The stock dialog styles versions other than the current
                // writer's as incompatible. Keep getDemoVersionLength's
                // actual file tag, but style both playable formats correctly.
                constexpr char singleTagCheck[] = "(%version == %demoVersion)";
                const size_t pos = src.find(singleTagCheck);
                if (pos != std::string::npos)
                    src.replace(pos, sizeof(singleTagCheck) - 1, "isDemoPlaybackVersion(%version)");
            }
            auto* ts = Engine::instance().script().ts();
            if (ts) { ts->executeNested(src, execPath); }
        } else if (auto* tsDso = Engine::instance().script().ts();
                   tsDso && fs.fileExists((logicalPath + ".dso").c_str())) {
            // Compiled-only installs (the demo) have name.cs.dso but no name.cs.
            return tsDso->executeFile(logicalPath);
        } else {
            auto* ts = Engine::instance().script().ts();
            const std::string function = ts ? ts->currentFunction() : std::string();
            const std::string file = ts && !ts->dbgFile().empty() ? ts->dbgFile() : "<runtime>";
            const std::string where = "TS:" + file +
                (function.empty() ? ":" + std::to_string(ts ? ts->dbgLine() : 0)
                                  : " [" + function + "]");
            Console::instance().printf(optional ? LogLevel::Debug : LogLevel::Error,
                "%s: %s exec file not found: %s", where.c_str(),
                optional ? "optional" : "required", execPath.c_str());
            return VMValue(optional ? 1 : 0);
        }
        return VMValue(1);
    });
    tsInstance->registerNative("autoExec", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string path = args[0].toString();
        auto data = Engine::instance().fs().read(path.c_str());
        if (data.empty()) data = Engine::instance().fs().read(("base/" + path).c_str());
        if (data.empty()) data = Engine::instance().fs().read(("scripts/" + path).c_str());
        if (data.empty()) return VMValue(0);
        auto* ts = Engine::instance().script().ts();
        if (!ts) return VMValue(0);
        ts->executeNested(std::string((const char*)data.data(), data.size()), path);
        return VMValue(1);
    });


    // nameToID: the id of a named (or numbered) object, -1 when none.
    tsInstance->registerNative("nameToId", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(-1);
        auto& engine = ScriptEngine::instance();
        const std::string handle = args[0].toString();
        for (const auto& object : engine.missionObjects())
            if (!object.name.empty() && strcasecmp(object.name.c_str(), handle.c_str()) == 0)
                return VMValue(object.id);
        if (auto* object = engine.findObject(handle.c_str())) return VMValue(engine.objectId(object));
        return VMValue(-1);
    });

    // filterString(text): the bad-word filter ($pref::enableBadWordFilter) censors words from a
    // list the executable carries; Torch has no list, so text passes through unchanged. An
    // unknown function here would turn every incoming IRC line into "0".
    tsInstance->registerNative("filterString", [](const auto& args) -> VMValue {
        return VMValue(args.empty() ? std::string("") : args[0].toString());
    });
    // The per-warrior player database (prefs/pyrdb<guid>) is not kept yet.
    // The player database: per player GUID, whether their text chat and voice are muted
    // (loadPlayerDatabase "prefs/pyrdb<guid>"; queryPlayerDatabase answers "<textMuted> <voiceMuted>").
    struct PlayerDb {
        std::string path;
        std::map<int64_t, std::pair<bool, bool>> muted;
        void save() const {
            if (path.empty()) return;
            std::ofstream out(path, std::ios::trunc);
            for (const auto& [guid, m] : muted) out << guid << " " << (m.first ? 1 : 0) << " " << (m.second ? 1 : 0) << "\n";
        }
    };
    static PlayerDb s_playerDb;
    tsInstance->registerNative("loadPlayerDatabase", [](const auto& args) -> VMValue {
        s_playerDb = PlayerDb{};
        const std::string relative = args.empty() ? std::string() : args[0].toString();
        const std::string out = Console::instance().getStringVariable("outputDir", "");
        if (relative.empty() || relative.find("..") != std::string::npos) return VMValue(1);
        s_playerDb.path = (out.empty() ? std::string(".") : out) + "/" + relative;
        std::ifstream in(s_playerDb.path);
        long long guid;
        int text, voice;
        while (in >> guid >> text >> voice) s_playerDb.muted[guid] = {text != 0, voice != 0};
        return VMValue(1);
    });
    tsInstance->registerNative("savePlayerDatabase", [](const auto&) -> VMValue {
        s_playerDb.save();
        return VMValue(1);
    });
    tsInstance->registerNative("queryPlayerDatabase", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        auto it = s_playerDb.muted.find((int64_t)std::atoll(args[0].toString().c_str()));
        if (it == s_playerDb.muted.end()) return VMValue("");
        return VMValue(std::string(it->second.first ? "1" : "0") + " " + (it->second.second ? "1" : "0"));
    });
    tsInstance->registerNative("setPlayerTextMuted", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        s_playerDb.muted[(int64_t)std::atoll(args[0].toString().c_str())].first = args[1].toBool();
        s_playerDb.save();
        return VMValue(1);
    });
    tsInstance->registerNative("setPlayerVoiceMuted", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        s_playerDb.muted[(int64_t)std::atoll(args[0].toString().c_str())].second = args[1].toBool();
        s_playerDb.save();
        return VMValue(1);
    });

    // nextToken(str, tokenName, delims) (stringFunctions.cc): skip leading delimiter characters,
    // store the text up to the next delimiter in the caller's local `%tokenName`, and return
    // what follows that delimiter.
    tsInstance->registerNative("nextToken", [this](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(std::string(""));
        const std::string text = args[0].toString(), name = args[1].toString(), delims = args[2].toString();
        size_t i = 0;
        while (i < text.size() && delims.find(text[i]) != std::string::npos) ++i;
        if (i >= text.size()) {
            tsInstance->setLocal(name, VMValue(std::string("")));
            return VMValue(std::string(""));
        }
        size_t end = i;
        while (end < text.size() && delims.find(text[end]) == std::string::npos) ++end;
        tsInstance->setLocal(name, VMValue(text.substr(i, end - i)));
        return VMValue(end < text.size() ? text.substr(end + 1) : std::string(""));
    });

    // getRecord/getRecordCount: newline-delimited records (stringFunctions.cc getUnit "\n").
    tsInstance->registerNative("getRecord", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(std::string(""));
        const auto records = splitRecords(args[0].toString());
        const int index = args[1].toInt();
        return index >= 0 && index < (int)records.size() ? VMValue(records[index]) : VMValue(std::string(""));
    });

    tsInstance->registerNative("getRecordCount", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string text = args[0].toString();
        return VMValue(text.empty() ? 0 : (int32_t)splitRecords(text).size());
    });

    // Track named audio sources (name -> source mapping for alxCreateSource)
    static std::unordered_map<std::string, SoundSource*> s_audioSources;
    static std::unordered_map<std::string, SoundBuffer*> s_audioBuffers;
    static int s_nextAudioHandle = 1;

    auto audioProfilePath = [](const std::string& profile) -> std::string {
        auto* object = ScriptEngine::instance().findObject(profile.c_str());
        if (!object || object->className != "AudioProfile") return {};
        auto it = object->fields.find("filename");
        if (it == object->fields.end()) return {};
        std::string path = it->second.toString();
        if (path.empty()) return {};
        if (path.find('.') == std::string::npos) path += ".wav";
        if (path.rfind("audio/", 0) != 0 && path.rfind("sound/", 0) != 0)
            path = "audio/" + path;
        return path;
    };
    auto audioProfileSettings = [](const std::string& profile, SoundSource& source) {
        auto* object = ScriptEngine::instance().findObject(profile.c_str());
        if (!object || object->className != "AudioProfile") return;
        auto field = [object](const char* name, const char* fallback = nullptr) -> VMValue {
            auto it = object->fields.find(name);
            if (it != object->fields.end()) return it->second;
            if (fallback) {
                it = object->fields.find(fallback);
                if (it != object->fields.end()) return it->second;
            }
            return VMValue();
        };
        std::string description = field("description", "audioDescription").toString();
        if (auto* desc = ScriptEngine::instance().findObject(description.c_str());
            desc && desc->className == "AudioDescription") {
            auto value = [desc](const char* name) -> VMValue {
                auto it = desc->fields.find(name);
                return it == desc->fields.end() ? VMValue() : it->second;
            };
            auto volume = desc->fields.find("volume");
            if (volume != desc->fields.end()) source.setVolume((float)volume->second.toDouble());
            const bool looping = value("isLooping").toBool() || value("looping").toBool();
            source.setLooping(looping);
            if (looping && (desc->fields.find("loopCount") != desc->fields.end() ||
                            desc->fields.find("minLoopGap") != desc->fields.end() ||
                            desc->fields.find("maxLoopGap") != desc->fields.end())) {
                source.setLoopSchedule(value("loopCount").toInt(),
                                       value("minLoopGap").toInt(),
                                       value("maxLoopGap").toInt());
            }
            if (value("is3D").toBool() || value("is3d").toBool())
                source.setDistance((float)value("referenceDistance").toDouble(),
                                   (float)value("maxDistance").toDouble());
        }
        auto value = [object](const char* name) -> VMValue {
            auto it = object->fields.find(name);
            return it == object->fields.end() ? VMValue() : it->second;
        };
        if (object->fields.find("volume") != object->fields.end())
            source.setVolume((float)value("volume").toDouble());
        if (value("looping").toBool()) source.setLooping(true);
        if (value("is3D").toBool() || value("is3d").toBool()) {
            source.setDistance((float)value("referenceDistance").toDouble(),
                               (float)value("maxDistance").toDouble());
            source.setPosition(source.position);
        }
    };
    auto purgeAudioHandle = [](const std::string& handle) {
        auto it = s_audioSources.find(handle);
        if (it != s_audioSources.end() && !Engine::instance().audio().isSourceAlive(it->second)) {
            s_audioSources.erase(it);
            s_audioBuffers.erase(handle);
        }
    };
    tsInstance->registerNative("cleanupAudio", [](const auto&) -> VMValue {
        auto& audio = Engine::instance().audio();
        if (audio.isInitialized()) audio.shutdown();
        // shutdown destroys every source, so no script handle may retain one.
        s_audioSources.clear();
        s_audioBuffers.clear();
        s_nextAudioHandle = 1;
        return VMValue(1);
    });
    tsInstance->registerNative("alxPlay", [audioProfilePath, audioProfileSettings, purgeAudioHandle](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        const std::string profileName = name;
        // Numeric handle from alxCreateSource → play that source directly
        if (!name.empty() && name.find_first_not_of("0123456789") == std::string::npos) {
            auto it = s_audioSources.find(name);
            if (it != s_audioSources.end()) {
                purgeAudioHandle(name);
                it = s_audioSources.find(name);
                if (it == s_audioSources.end()) return VMValue(0);
                auto bit = s_audioBuffers.find(name);
                if (bit != s_audioBuffers.end()) it->second->play(bit->second);
                return VMValue(atoi(name.c_str()));
            }
        }
        std::string profilePath = audioProfilePath(name);
        if (!profilePath.empty()) name = profilePath;
        // Try creating a one-shot source from the profile path or sound/Name.
        auto& audio = Engine::instance().audio();
        auto loadAndPlay = [&](const std::string& path) -> VMValue {
            SoundBuffer* buf = audio.loadSound(path.c_str());
            if (!buf) return VMValue(0);
            SoundSource* src = audio.createSource();
            if (!src) return VMValue(0);
            audioProfileSettings(profileName, *src);
            src->play(buf);
            int h = s_nextAudioHandle++;
            s_audioSources[std::to_string(h)] = src;
            s_audioBuffers[std::to_string(h)] = buf;
            return VMValue(h);
        };
        if (profilePath.empty() == false) {
            VMValue handle = loadAndPlay(name);
            if (handle.toInt() != 0) return handle;
        }
        if (name.find('/') != std::string::npos) {
            VMValue handle = loadAndPlay(name);
            if (handle.toInt() != 0) return handle;
        }
        // Map T2 sound names to files
        std::string path = "sound/" + name + ".wav";
        VMValue handle = loadAndPlay(path);
        if (handle.toInt() != 0) return handle;
        path = "sound/" + name + ".ogg";
        handle = loadAndPlay(path);
        if (handle.toInt() != 0) return handle;
        // Try lowercase variants
        for (auto& c : name) c = (char)tolower((unsigned char)c);
        path = "sound/" + name + ".wav";
        handle = loadAndPlay(path);
        if (handle.toInt() != 0) return handle;
        path = "sound/" + name + ".ogg";
        handle = loadAndPlay(path);
        if (handle.toInt() != 0) return handle;
        return VMValue(0);
    });


    // compile(path) — compile a .cs/.gui file to .dso for caching
    tsInstance->registerNative("compile", [this](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string path = args[0].toString();
        std::string ext = path.size() > 3 ? path.substr(path.size() - 3) : "";
        if (ext != ".cs" && ext != ".gui") return VMValue(0);
        const char* target = T2Version::dsoCompilerTarget();
        if (!target) {
            Console::instance().printf(LogLevel::Error, "No native DSO compiler target for build %u",
                (unsigned)T2Version::build());
            return VMValue(0);
        }
        auto data = Engine::instance().fs().read(path.c_str());
        if (data.empty()) return VMValue(0);
        std::string src((const char*)data.data(), data.size());
        std::string outDir = Console::instance().getStringVariable("outputDir", "");
        std::string modPath = Console::instance().getStringVariable("modPath", "base");
        if (outDir.empty()) return VMValue(0);
        std::string dsoPath = outDir + "/" + modPath + "/" + path + ".dso";
        // Invoke the external compiler without a shell. Failed compilation
        // must not create a valid-looking empty cache that hides source code.
        const auto dir = dsoPath.substr(0, dsoPath.rfind('/'));
        std::error_code fsError;
        std::filesystem::create_directories(dir, fsError);
        if (fsError) return VMValue(0);
        std::string tmpPath = dsoPath + ".src.tmp";
        { FILE* f = fopen(tmpPath.c_str(), "w"); if (f) { fwrite(src.data(), 1, src.size(), f); fclose(f); } }
        if (!std::filesystem::exists(tmpPath)) return VMValue(0);
        std::string cmd = Console::instance().getStringVariable("nodePath");
        if (cmd.empty()) cmd = "node";
        std::string compilerScript = Console::instance().getStringVariable("compilerScript");
        if (compilerScript.empty())
            compilerScript = Console::instance().getStringVariable("$compilerScript");
        if (compilerScript.empty()) {
            namespace fs = std::filesystem;
            std::vector<fs::path> candidates;
            if (const char* base = SDL_GetBasePath()) {
                const fs::path bin(base);
                candidates.push_back(bin / "torque-dso.js");
                candidates.push_back(bin / ".." / "share" / "torch" / "torque-dso.js");
                candidates.push_back(bin / ".." / "torque-dso.js");
            }
            candidates.emplace_back("torque-dso.js");
            for (const auto& candidate : candidates) {
                std::error_code ec;
                if (fs::is_regular_file(candidate, ec)) {
                    compilerScript = candidate.string();
                    break;
                }
            }
            if (compilerScript.empty()) {
                Console::instance().printf(LogLevel::Error, "Cannot find torque-dso.js for native compilation");
                unlink(tmpPath.c_str());
                return VMValue(0);
            }
        }
#ifdef _WIN32
        const int spawnResult = 0;
        const int waitResult = 0;
        const int status = torch_spawn({cmd, compilerScript, tmpPath, dsoPath, target}, true);
#else
        std::vector<char*> compilerArgv;
        compilerArgv.push_back(const_cast<char*>(cmd.c_str()));
        compilerArgv.push_back(const_cast<char*>(compilerScript.c_str()));
        compilerArgv.push_back(const_cast<char*>(tmpPath.c_str()));
        compilerArgv.push_back(const_cast<char*>(dsoPath.c_str()));
        compilerArgv.push_back(const_cast<char*>(target));
        compilerArgv.push_back(nullptr);
        pid_t pid = 0;
        const int spawnResult = posix_spawnp(&pid, cmd.c_str(), nullptr, nullptr,
                                             compilerArgv.data(), environ);
        int status = 0;
        const int waitResult = spawnResult == 0 ? waitpid(pid, &status, 0) : -1;
#endif
        unlink(tmpPath.c_str());
        if (spawnResult != 0 || waitResult < 0 || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0 || !std::filesystem::exists(dsoPath))
            return VMValue(0);
        if (!tsInstance->writeCompileDependencyManifest(dsoPath, path))
            return VMValue(0);
        return VMValue(1);
    });

    // Missing startup function stubs
    tsInstance->registerNative("activateDirectInput", [](const auto&) -> VMValue {
        Engine::instance().platform().setRelativeMouse(true);
        Engine::instance().platform().showMouse(false);
        return VMValue(1);
    });
    tsInstance->registerNative("deactivateDirectInput", [](const auto&) -> VMValue {
        Engine::instance().platform().setRelativeMouse(false);
        Engine::instance().platform().showMouse(true);
        return VMValue(1);
    });
    tsInstance->registerNative("setNetPort", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            Console::instance().setVariable("Pref::Net::Port", args[0].toInt());
            Console::instance().printf(LogLevel::Debug, "setNetPort: %d", args[0].toInt());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("queryMasterGameTypes", [this](const auto&) -> VMValue {
        if (!won::WonRuntime::instance().enabled()) return VMValue(1);
        std::vector<std::string> games, missions;
        if (won::WonRuntime::instance().masterGameTypes(games, missions)) {
            // The stock script callbacks (ChooseFilterDlg.cs) fill the filter dialog's lists.
            tsInstance->callFunction("clearGameTypes", {});
            for (const std::string& g : games) tsInstance->callFunction("addGameType", {VMValue(g)});
            tsInstance->callFunction("clearMissionTypes", {});
            for (const std::string& m : missions) tsInstance->callFunction("addMissionType", {VMValue(m)});
            tsInstance->callFunction("sortGameAndMissionTypeLists", {});
        }
        return VMValue(1);
    });
    tsInstance->registerNative("cancel", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(ScriptEngine::instance().ts()->cancelEvent(args[0].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("cancelEvent", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(ScriptEngine::instance().ts()->cancelEvent(args[0].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("cls", [](const auto&) -> VMValue {
        return VMValue(1);
    });
    // Common GUI control method stubs
    auto getListCtrl = [](const std::string& name) -> GuiControl* {
        auto& g = Engine::instance().guiRenderer();
        auto* ctl = g.findControl(name);
        if (!ctl && ScriptEngine::instance().findObject(name.c_str()))
            ctl = g.soToGui(name, nullptr);
        return ctl;
    };
    tsInstance->registerNative("DbgFileView::open", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2||!TorchPath::isSafeLogicalPath(args[1].toString().c_str())) return VMValue(0);
        auto* view=getListCtrl(args[0].toString());
        if (!view) return VMValue(0);
        const std::string text=Engine::instance().fs().readText(args[1].toString().c_str());
        if (text.empty()&&!Engine::instance().fs().fileExists(args[1].toString().c_str())) return VMValue(0);
        view->fields["debugFileName"]=args[1].toString();
        view->listRows.clear(); view->listRowIds.clear(); view->selectedRow=-1;
        std::string line;
        for (char c:text) {
            if (c=='\n') {
                if (!line.empty()&&line.back()=='\r') line.pop_back();
                view->listRowIds.push_back((int)view->listRows.size()+1);
                view->listRows.push_back(std::move(line)); line.clear();
            } else line.push_back(c);
        }
        if (!line.empty()||text.empty()||text.back()!='\n') {
            if (!line.empty()&&line.back()=='\r') line.pop_back();
            view->listRowIds.push_back((int)view->listRows.size()+1);
            view->listRows.push_back(std::move(line));
        }
        view->fields["debugCurrentLine"]="1";
        view->selectedRow=view->listRows.empty()?-1:0;
        return VMValue(1);
    });
    tsInstance->registerNative("DbgFileView::getCurrentLine", [getListCtrl](const auto& args) -> VMValue {
        auto* view=getListCtrl(args.empty()?"":args[0].toString());
        char result[320];
        const std::string file=view?GuiShared::field(*view,"debugPcFileName"):std::string();
        const int line=view?std::atoi(GuiShared::field(*view,"debugPcLine","-1").c_str()):-1;
        std::snprintf(result,sizeof(result),"%s\t%d",file.c_str(),line);
        return VMValue(result);
    });
    tsInstance->registerNative("DbgFileView::setCurrentLine", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        if (auto* view=getListCtrl(args[0].toString())) {
            const int line=args[1].toInt();
            if (args[2].toBool()) {
                view->fields["debugPcFileName"]=GuiShared::field(*view,"debugFileName");
                view->fields["debugPcLine"]=std::to_string(line);
            }
            if (!args[2].toBool()||line>=0) {
                view->fields["debugCurrentLine"]=std::to_string(line);
                view->selectedRow=line>0&&line<=(int)view->listRows.size()?line-1:-1;
                if (line>0&&!view->listRows.empty()) {
                    const float rowHeight=GuiRenderer::textListRowHeightForControl(view);
                    view->contentH=(float)view->listRows.size()*rowHeight;
                    const float rowTop=(float)(line-1)*rowHeight;
                    GuiControl* scroll=view->parent;
                    while (scroll&&scroll->className!="GuiScrollCtrl") scroll=scroll->parent;
                    if (scroll) {
                        const float extent=scroll->extentY;
                        if (scroll->contentH<view->contentH) scroll->contentH=view->contentH;
                        if (rowTop<scroll->scrollY) scroll->scrollY=rowTop;
                        else if (rowTop+rowHeight>scroll->scrollY+extent)
                            scroll->scrollY=rowTop+rowHeight-extent;
                        scroll->scrollY=std::clamp(scroll->scrollY,0.0f,
                            std::max(0.0f,view->contentH-extent));
                    } else view->scrollY=rowTop;
                }
            }
            view->fields["debugDisplayLine"]=std::to_string(args[2].toInt());
        }
        return VMValue("");
    });
    tsInstance->registerNative("DbgFileView::findString", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        auto* view=getListCtrl(args[0].toString());
        if (!view) return VMValue(0);
        std::string wanted=lowerName(args[1].toString());
        const bool continuing=lowerName(GuiShared::field(*view,"debugFindString"))==wanted;
        const int start=continuing?std::max(0,std::atoi(GuiShared::field(*view,"debugFindLine","0").c_str())):0;
        const size_t startOffset=continuing
            ?(size_t)std::max(0,std::atoi(GuiShared::field(*view,"debugFindOffset","-1").c_str())+1):0;
        for (size_t line=(size_t)start;line<view->listRows.size();++line) {
            const size_t offset=line==(size_t)start?startOffset:0;
            const std::string text=lowerName(view->listRows[line]);
            const size_t found=text.find(wanted,offset);
            if (found!=std::string::npos) {
                view->fields["debugCurrentLine"]=std::to_string(line+1);
                view->fields["debugFindString"]=args[1].toString();
                view->fields["debugFindLine"]=std::to_string(line);
                view->fields["debugFindOffset"]=std::to_string(found);
                view->selectedRow=(int)line;
                return VMValue(1);
            }
        }
        view->fields["debugFindLine"]="-1";
        view->fields["debugFindOffset"]="-1";
        view->selectedRow=-1;
        return VMValue(0);
    });
    tsInstance->registerNative("DbgFileView::setBreakPosition", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>1) if (auto* view=getListCtrl(args[0].toString())) {
            const int line=args[1].toInt();
            if (line<=0||line>(int)view->listRows.size()) return VMValue("");
            view->fields["debugBreakPosition:"+std::to_string(args[1].toInt())]="1";
        }
        return VMValue("");
    });
    tsInstance->registerNative("DbgFileView::setBreak", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>1) if (auto* view=getListCtrl(args[0].toString())) {
            const int line=args[1].toInt();
            if (line<=0||line>(int)view->listRows.size()) return VMValue("");
            view->fields["debugBreak:"+std::to_string(args[1].toInt())]="1";
        }
        return VMValue("");
    });
    tsInstance->registerNative("DbgFileView::removeBreak", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>1) if (auto* view=getListCtrl(args[0].toString()))
            view->fields.erase("debugBreak:"+std::to_string(args[1].toInt()));
        return VMValue("");
    });
    tsInstance->registerNative("DbgFileView::clearBreakPositions", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) if (auto* view=getListCtrl(args[0].toString()))
            for (auto it=view->fields.begin();it!=view->fields.end();) {
                if (it->first.rfind("debugBreakPosition:",0)==0||it->first.rfind("debugBreak:",0)==0)
                    it=view->fields.erase(it);
                else ++it;
            }
        return VMValue("");
    });
    tsInstance->registerNative("EditManager::setBookmark", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2||!Engine::instance().hasGame()) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor) return VMValue("");
        const int index=args[1].toInt();
        if (index<0||index>9) return VMValue("");
        Game& game=Engine::instance().game();
        const std::string prefix="editBookmark"+std::to_string(index)+".";
        auto formatPoint=[](const Point3F& point) {
            char buffer[96];
            std::snprintf(buffer,sizeof(buffer),"%g %g %g",point.x,point.y,point.z);
            return std::string(buffer);
        };
        editor->fields[prefix+"cameraPosition"]=formatPoint(game.getFreeCamPos());
        editor->fields[prefix+"cameraTarget"]=formatPoint(game.getFreeCamTarget());
        editor->fields[prefix+"cameraActive"]=game.isFreeCamActive()?"1":"0";
        editor->fields[prefix+"hasControlTransform"]="0";
        editor->fields[prefix+"controlObject"]="";
        editor->fields[prefix+"controlTransform"]="";
        if (auto* connection=EngineObjects::get<GameConnection>("ServerConnection")) {
            const std::string controlObject=connection->controlObject();
            if (SceneObject* control=EngineObjects::get<SceneObject>(controlObject)) {
                editor->fields[prefix+"controlObject"]=controlObject;
                editor->fields[prefix+"controlTransform"]=TorqueMath::format(control->transform);
                editor->fields[prefix+"hasControlTransform"]="1";
            }
        }
        editor->fields["editBookmark"]=std::to_string(index);
        return VMValue("");
    });
    tsInstance->registerNative("EditManager::gotoBookmark", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2||!Engine::instance().hasGame()) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor) return VMValue("");
        const int index=args[1].toInt();
        if (index<0||index>9) return VMValue("");
        const std::string prefix="editBookmark"+std::to_string(index)+".";
        const auto cameraPosition=editor->fields.find(prefix+"cameraPosition");
        const auto cameraTarget=editor->fields.find(prefix+"cameraTarget");
        if (cameraPosition==editor->fields.end()||cameraTarget==editor->fields.end()) return VMValue("");
        Game& game=Engine::instance().game();
        bool restoredControl=false;
        if (editor->fields[prefix+"hasControlTransform"]=="1")
            if (SceneObject* control=EngineObjects::get<SceneObject>(editor->fields[prefix+"controlObject"])) {
                control->transform=TorqueMath::parse(editor->fields[prefix+"controlTransform"]);
                control->setMaskBits(0xFFFFFFFFu&~1u);
                if (control->script) {
                    std::string worldTransform=TorqueMath::format(control->transform);
                    float values[7]{};
                    if (std::sscanf(worldTransform.c_str(),"%f %f %f %f %f %f %f",&values[0],&values[1],&values[2],
                                    &values[3],&values[4],&values[5],&values[6])==7) {
                        values[6]*=180.0f/(float)M_PI;
                        char formatted[160];
                        std::snprintf(formatted,sizeof(formatted),"%g %g %g %g %g %g %g",values[0],values[1],values[2],
                                      values[3],values[4],values[5],values[6]);
                        game.world().setMissionObjectTransform(control->script->name,formatted);
                    }
                }
                restoredControl=true;
        }
        if (!restoredControl) {
            Point3F pos{},target{};
            std::sscanf(cameraPosition->second.c_str(),"%f %f %f",&pos.x,&pos.y,&pos.z);
            std::sscanf(cameraTarget->second.c_str(),"%f %f %f",&target.x,&target.y,&target.z);
            game.setFreeCamPos(pos);
            game.setFreeCamTarget(target);
            game.setFreeCamActive(editor->fields[prefix+"cameraActive"]=="1");
        }
        editor->fields["editBookmark"]=std::to_string(index);
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::toggle", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            // GuiEditCtrl starts in edit mode in retail, so an absent script-side
            // mirror must mean true on the first toggle.
            const bool editing=GuiShared::field(*editor,"editMode","1")=="1";
            editor->fields["editMode"]=editing?"0":"1";
            editor->active=!editing;
            if (auto* selected=getListCtrl(GuiShared::field(*editor,"editSelectedControl")))
                selected->selected=false;
            editor->fields.erase("editSelectedControl");
            if (!editing) editor->fields.erase("editAddSet");
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::justify", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor||GuiShared::field(*editor,"editMode","1")!="1") return VMValue("");
        auto* selected=getListCtrl(GuiShared::field(*editor,"editSelectedControl"));
        if (!selected||!selected->parent) return VMValue("");
        if (auto* root=getListCtrl(GuiShared::field(*editor,"editRoot"))) {
            bool withinRoot=false;
            for (auto* ancestor=selected;ancestor;ancestor=ancestor->parent)
                if (ancestor==root) { withinRoot=true; break; }
            if (!withinRoot) return VMValue("");
        }
        const std::string mode=lowerName(args[1].toString());
        const float parentW=selected->parent->extentX,parentH=selected->parent->extentY;
        if (mode=="left") selected->posX=0;
        else if (mode=="right") selected->posX=std::max(0.0f,parentW-selected->extentX);
        else if (mode=="center"||mode=="centerhorizontal") selected->posX=(parentW-selected->extentX)*0.5f;
        else if (mode=="top") selected->posY=0;
        else if (mode=="bottom") selected->posY=std::max(0.0f,parentH-selected->extentY);
        else if (mode=="centervertical") selected->posY=(parentH-selected->extentY)*0.5f;
        else if (mode=="centerboth") {
            selected->posX=(parentW-selected->extentX)*0.5f;
            selected->posY=(parentH-selected->extentY)*0.5f;
        }
        return VMValue("");
    });
    auto updateTerrainPreview=[getListCtrl](GuiControl* control) {
        if (!control||!Engine::instance().hasGame()) return;
        TerrainBlock* terrain=Engine::instance().game().world().terrain();
        if (!terrain||!terrain->loaded||terrain->heights.empty()) return;
        constexpr int previewSize=128;
        const float rootX=std::strtof(GuiShared::field(*control,"terrainPreviewRootX",std::to_string(terrain->size).c_str()).c_str(),nullptr);
        const float rootY=std::strtof(GuiShared::field(*control,"terrainPreviewRootY",std::to_string(-terrain->size).c_str()).c_str(),nullptr);
        const float originX=std::strtof(GuiShared::field(*control,"terrainPreviewOriginX","0").c_str(),nullptr);
        const float originY=std::strtof(GuiShared::field(*control,"terrainPreviewOriginY","0").c_str(),nullptr);
        if (!std::isfinite(rootX)||!std::isfinite(rootY)||!std::isfinite(originX)||!std::isfinite(originY)) return;
        const auto [minIt,maxIt]=std::minmax_element(terrain->heights.begin(),terrain->heights.end());
        const float minimum=*minIt*terrain->heightScale,maximum=*maxIt*terrain->heightScale;
        const float range=maximum-minimum;
        std::vector<uint8_t> pixels(previewSize*previewSize*4,255);
        for (int y=0;y<previewSize;++y) for (int x=0;x<previewSize;++x) {
            const int sx=TerrainRegisters::Context::wrap((int)std::floor(originX+
                (float)x/previewSize*std::abs(rootX)),terrain->size);
            const int sy=TerrainRegisters::Context::wrap((int)std::floor(originY+
                (float)y/previewSize*std::abs(rootY)),terrain->size);
            const float height=terrain->heights[(size_t)sy*terrain->size+sx]*terrain->heightScale;
            const uint8_t grey=(uint8_t)std::lround(range>1e-6f?std::clamp((height-minimum)/range,0.0f,1.0f)*255.0f:127.0f);
            const size_t index=((size_t)y*previewSize+x)*4;
            pixels[index]=pixels[index+1]=pixels[index+2]=grey;
        }
        control->terraformerPreview.destroy();
        control->terraformerPreview.loadRaw(pixels.data(),previewSize,previewSize,4);
    };
    tsInstance->registerNative("GuiTerrPreviewCtrl::getRoot", [getListCtrl](const auto& args) -> VMValue {
        auto* control=getListCtrl(args.empty()?"":args[0].toString());
        char value[64];
        const float x=control?std::strtof(GuiShared::field(*control,"terrainPreviewRootX","0").c_str(),nullptr):0.0f;
        const float y=control?-std::strtof(GuiShared::field(*control,"terrainPreviewRootY","0").c_str(),nullptr):0.0f;
        std::snprintf(value,sizeof(value),"%f %f",(double)x,(double)y);
        return VMValue(value);
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::getOrigin", [getListCtrl](const auto& args) -> VMValue {
        auto* control=getListCtrl(args.empty()?"":args[0].toString());
        char value[64];
        const float x=control?std::strtof(GuiShared::field(*control,"terrainPreviewOriginX","0").c_str(),nullptr):0.0f;
        const float y=control?-std::strtof(GuiShared::field(*control,"terrainPreviewOriginY","0").c_str(),nullptr):0.0f;
        std::snprintf(value,sizeof(value),"%f %f",(double)x,(double)y);
        return VMValue(value);
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::getValue", [getListCtrl](const auto& args) -> VMValue {
        auto* control=getListCtrl(args.empty()?"":args[0].toString());
        char value[96];
        const float x=control?std::strtof(GuiShared::field(*control,"terrainPreviewRootX","0").c_str(),nullptr):0.0f;
        const float y=control?-std::strtof(GuiShared::field(*control,"terrainPreviewRootY","0").c_str(),nullptr):0.0f;
        const float ox=control?std::strtof(GuiShared::field(*control,"terrainPreviewOriginX","0").c_str(),nullptr):0.0f;
        const float oy=control?-std::strtof(GuiShared::field(*control,"terrainPreviewOriginY","0").c_str(),nullptr):0.0f;
        std::snprintf(value,sizeof(value),"%f %f %f %f",(double)x,(double)y,(double)ox,(double)oy);
        return VMValue(value);
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::setRoot", [getListCtrl,updateTerrainPreview](const auto& args) -> VMValue {
        auto* control=getListCtrl(args.empty()?"":args[0].toString());
        if (control) {
            const float x=std::strtof(GuiShared::field(*control,"terrainPreviewRootX","0").c_str(),nullptr)+
                          std::strtof(GuiShared::field(*control,"terrainPreviewOriginX","0").c_str(),nullptr);
            const float y=std::strtof(GuiShared::field(*control,"terrainPreviewRootY","0").c_str(),nullptr)+
                          std::strtof(GuiShared::field(*control,"terrainPreviewOriginY","0").c_str(),nullptr);
            control->fields["terrainPreviewRootX"]=std::to_string(x);
            control->fields["terrainPreviewRootY"]=std::to_string(y);
            control->fields["terrainPreviewOriginX"]="0";
            control->fields["terrainPreviewOriginY"]="0";
            updateTerrainPreview(control);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::setOrigin", [getListCtrl,updateTerrainPreview](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* control=getListCtrl(args[0].toString());
        const float x=args[1].toFloat(),y=args[2].toFloat();
        if (control&&std::isfinite(x)&&std::isfinite(y)) {
            control->fields["terrainPreviewOriginX"]=std::to_string(x);
            control->fields["terrainPreviewOriginY"]=std::to_string(-y);
            updateTerrainPreview(control);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::setValue", [getListCtrl,updateTerrainPreview](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* control=getListCtrl(args[0].toString());
        float x=0,y=0,ox=0,oy=0;
        if (std::sscanf(args[1].toString().c_str(),"%f %f %f %f",&x,&y,&ox,&oy)!=4) return VMValue("");
        if (control&&std::isfinite(x)&&std::isfinite(y)&&std::isfinite(ox)&&std::isfinite(oy)) {
            control->fields["terrainPreviewRootX"]=std::to_string(x);
            control->fields["terrainPreviewRootY"]=std::to_string(-y);
            control->fields["terrainPreviewOriginX"]=std::to_string(ox);
            control->fields["terrainPreviewOriginY"]=std::to_string(-oy);
            updateTerrainPreview(control);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::reset", [getListCtrl,updateTerrainPreview](const auto& args) -> VMValue {
        auto* control=getListCtrl(args.empty()?"":args[0].toString());
        if (control) {
            control->fields["terrainPreviewRootX"]="0";
            control->fields["terrainPreviewRootY"]="0";
            control->fields["terrainPreviewOriginX"]="0";
            control->fields["terrainPreviewOriginY"]="0";
            updateTerrainPreview(control);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiAviBitmapCtrl::setFilename", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>1) if (auto* control=getListCtrl(args[0].toString()))
            GuiShared::setAviFilename(*control,args[1].toString());
        return VMValue("");
    });
    tsInstance->registerNative("GuiAviBitmapCtrl::play", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) if (auto* control=getListCtrl(args[0].toString()))
            GuiShared::playAvi(*control,GuiShared::field(*control,"aviFileName",control->bitmap));
        return VMValue("");
    });
    tsInstance->registerNative("GuiAviBitmapCtrl::stop", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) if (auto* control=getListCtrl(args[0].toString())) GuiShared::stopAvi(*control);
        return VMValue("");
    });
    auto findHudSlot=[](GuiControl* ctl,int index,bool create) -> GuiControl::HudSlot* {
        if (!ctl||index<0||index>=256) return nullptr;
        if ((size_t)index>=ctl->hudSlots.size()) {
            if (!create) return nullptr;
            ctl->hudSlots.resize((size_t)index+1);
        }
        auto& slot=ctl->hudSlots[(size_t)index];
        if (create) slot.name=std::to_string(index);
        return &slot;
    };
    auto hudAdd=[getListCtrl,findHudSlot](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* ctl=getListCtrl(args[0].toString());
        auto* slot=findHudSlot(ctl,args[1].toInt(),true);
        if (slot) { slot->amount=args[2].toInt(); slot->visible=true; }
        return VMValue("");
    };
    auto hudRemove=[getListCtrl,findHudSlot](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        if (auto* slot=findHudSlot(getListCtrl(args[0].toString()),args[1].toInt(),false))
            slot->visible=slot->active=false;
        return VMValue("");
    };
    auto hudSetActive=[getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        if (auto* ctl=getListCtrl(args[0].toString())) {
            ctl->activeHudSlot=args[1].toInt();
            for (size_t i=0;i<ctl->hudSlots.size();++i)
                ctl->hudSlots[i].active=(int)i==ctl->activeHudSlot;
        }
        return VMValue("");
    };
    auto hudSetAmount=[getListCtrl,findHudSlot](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        if (auto* slot=findHudSlot(getListCtrl(args[0].toString()),args[1].toInt(),false))
            slot->amount=args[2].toInt();
        return VMValue("");
    };
    auto hudClearAll=[getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) if (auto* ctl=getListCtrl(args[0].toString())) {
            ctl->hudSlots.clear(); ctl->activeHudSlot=-1;
        }
        return VMValue("");
    };
    auto hudSetSlotBitmap=[getListCtrl,findHudSlot](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        if (auto* slot=findHudSlot(getListCtrl(args[0].toString()),args[1].toInt(),true))
            slot->bitmap=args[2].toString();
        return VMValue("");
    };
    auto hudSetBitmapField=[getListCtrl](const auto& args,const char* field) -> VMValue {
        if (args.size()>=2) if (auto* ctl=getListCtrl(args[0].toString())) ctl->fields[field]=args[1].toString();
        return VMValue("");
    };
    auto registerHudInventory=[&](const char* ns,const char* add,const char* remove,const char* active,
                                  const char* amount,const char* slotBitmap,const char* infiniteBitmap) {
        const std::string prefix=std::string(ns)+"::";
        tsInstance->registerNative(prefix+add,hudAdd);
        tsInstance->registerNative(prefix+remove,hudRemove);
        tsInstance->registerNative(prefix+active,hudSetActive);
        tsInstance->registerNative(prefix+amount,hudSetAmount);
        tsInstance->registerNative(prefix+slotBitmap,hudSetSlotBitmap);
        tsInstance->registerNative(prefix+"clearAll",hudClearAll);
        tsInstance->registerNative(prefix+"setBackGroundBitmap",[hudSetBitmapField](const auto& args) {
            return hudSetBitmapField(args,"backgroundBitmap");
        });
        tsInstance->registerNative(prefix+"setHighLightBitmap",[hudSetBitmapField](const auto& args) {
            return hudSetBitmapField(args,"highlightBitmap");
        });
        tsInstance->registerNative(prefix+infiniteBitmap,[hudSetBitmapField,getListCtrl](const auto& args) {
            const VMValue result=hudSetBitmapField(args,"infiniteAmmoBitmap");
            if (args.size()>=2) if (auto* ctl=getListCtrl(args[0].toString()))
                ctl->fields["infiniteAmountBitmap"]=args[1].toString();
            return result;
        });
    };
    registerHudInventory("HudInventory","addInventory","removeInventory","setActiveInventory",
                         "setAmount","setInventoryBitmap","setInfiniteAmountBitmap");
    registerHudInventory("HudWeapons","addWeapon","removeWeapon","setActiveWeapon",
                         "setAmmo","setWeaponBitmap","setInfiniteAmmoBitmap");
    registerHudInventory("HudVehicleWeapon","addWeapon","removeWeapon","setActiveWeapon",
                         "setAmount","setWeaponBitmap","setInfiniteAmountBitmap");
    auto editFrameColor = [](GuiControl* viewport) {
        ColorF color{1.0f,0.78f,0.12f,0.95f};
        if (!viewport) return color;
        const std::string value=GuiShared::field(*viewport,"consoleFrameColor");
        if (value.empty()) return color;
        float components[4]={1.0f,1.0f,1.0f,1.0f};
        const int count=std::sscanf(value.c_str(),"%f %f %f %f",
                                    &components[0],&components[1],&components[2],&components[3]);
        if (count<3) return color;
        const float scale=std::max({components[0],components[1],components[2]})>1.0f?1.0f/255.0f:1.0f;
        color={std::clamp(components[0]*scale,0.0f,1.0f),
               std::clamp(components[1]*scale,0.0f,1.0f),
               std::clamp(components[2]*scale,0.0f,1.0f),
               count>3?std::clamp(components[3]*scale,0.0f,1.0f):0.95f};
        return color;
    };
    tsInstance->registerNative("edittsctrl::renderline", [getListCtrl,editFrameColor](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* viewport=getListCtrl(args[0].toString());
        Point3F start{},end{};
        if (!viewport||!parseVector(args[1],start)||!parseVector(args[2],end)||viewport->editPrimitives.size()>=1024)
            return VMValue("");
        GuiControl::EditPrimitive primitive;
        primitive.type=GuiControl::EditPrimitive::Line;
        primitive.a=start; primitive.b=end;
        const float width=args.size()>3?args[3].toFloat():
            std::strtof(GuiShared::field(*viewport,"consoleLineWidth","1").c_str(),nullptr);
        primitive.width=std::clamp(width,1.0f,8.0f);
        primitive.color=editFrameColor(viewport);
        viewport->editPrimitives.push_back(primitive);
        return VMValue("");
    });
    tsInstance->registerNative("edittsctrl::rendersphere", [getListCtrl,editFrameColor](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* viewport=getListCtrl(args[0].toString());
        Point3F position{};
        const float radius=args[2].toFloat();
        if (!viewport||!parseVector(args[1],position)||!std::isfinite(radius)||radius<0||viewport->editPrimitives.size()>=1024)
            return VMValue("");
        GuiControl::EditPrimitive primitive;
        primitive.type=GuiControl::EditPrimitive::Sphere;
        primitive.a=position; primitive.radius=radius;
        const int level=std::clamp(args.size()>3?args[3].toInt():
            std::atoi(GuiShared::field(*viewport,"consoleSphereLevel","1").c_str()),0,4);
        primitive.segments=std::clamp(8<<level,8,64);
        primitive.color=editFrameColor(viewport);
        viewport->editPrimitives.push_back(primitive);
        return VMValue("");
    });
    tsInstance->registerNative("edittsctrl::rendercircle", [getListCtrl,editFrameColor](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue("");
        auto* viewport=getListCtrl(args[0].toString());
        Point3F position{},normal{};
        const float radius=args[3].toFloat();
        if (!viewport||!parseVector(args[1],position)||!parseVector(args[2],normal)||
            !std::isfinite(radius)||radius<0||viewport->editPrimitives.size()>=1024) return VMValue("");
        GuiControl::EditPrimitive primitive;
        primitive.type=GuiControl::EditPrimitive::Circle;
        primitive.a=position; primitive.b=normal; primitive.radius=radius;
        primitive.segments=std::clamp(args.size()>4?args[4].toInt():
            std::atoi(GuiShared::field(*viewport,"consoleCircleSegments","24").c_str()),4,64);
        primitive.color=editFrameColor(viewport);
        viewport->editPrimitives.push_back(primitive);
        return VMValue("");
    });
    tsInstance->registerNative("edittsctrl::rendertriangle", [getListCtrl,editFrameColor](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue("");
        auto* viewport=getListCtrl(args[0].toString());
        GuiControl::EditPrimitive primitive;
        primitive.type=GuiControl::EditPrimitive::Triangle;
        if (!viewport||!parseVector(args[1],primitive.a)||!parseVector(args[2],primitive.b)||
            !parseVector(args[3],primitive.c)||viewport->editPrimitives.size()>=1024) return VMValue("");
        primitive.color=editFrameColor(viewport);
        viewport->editPrimitives.push_back(primitive);
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::setRoot", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                const std::string rootName=args[1].toString();
                ctl->fields["editRoot"] = rootName;
                if (auto* root=getListCtrl(rootName)) {
                    auto withinRoot=[root](GuiControl* child) {
                        for (auto* current=child;current;current=current->parent)
                            if (current==root) return true;
                        return false;
                    };
                    if (auto* selected=getListCtrl(GuiShared::field(*ctl,"editSelectedControl"));
                        selected&&!withinRoot(selected)) {
                        selected->selected=false;
                        ctl->fields.erase("editSelectedControl");
                    }
                    if (auto* addSet=getListCtrl(GuiShared::field(*ctl,"editAddSet"));
                        addSet&&!withinRoot(addSet)) ctl->fields["editAddSet"]=root->name;
                }
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::setCurrentAddSet", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                ctl->fields["editAddSet"] = args[1].toString();
                ctl->fields.erase("editSelectedControl");
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::addNewCtrl", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* editor = getListCtrl(args[0].toString());
        auto* child = getListCtrl(args[1].toString());
        if (!editor || !child) return VMValue("");
        if (auto* previous = getListCtrl(GuiShared::field(*editor, "editSelectedControl"));
            previous && previous != child) previous->selected = false;
        std::string parentName = GuiShared::field(*editor, "editAddSet");
        if (parentName.empty()) parentName = GuiShared::field(*editor, "editRoot");
        auto* parent = getListCtrl(parentName);
        if (parent && parent != child) parent->addChild(child);
        editor->fields["editAddSet"] = parentName;
        editor->fields["editSelectedControl"] = child->name;
        child->selected = true;
        return VMValue("");
    });
    tsInstance->registerNative("GuiEditCtrl::select", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* editor = getListCtrl(args[0].toString());
        auto* selected = getListCtrl(args[1].toString());
        if (editor && selected) {
            if (auto* previous = getListCtrl(GuiShared::field(*editor, "editSelectedControl"));
                previous && previous != selected) previous->selected = false;
            editor->fields.erase("editSelectedControl");
            auto* root=getListCtrl(GuiShared::field(*editor,"editRoot"));
            if (selected!=root) {
                editor->fields["editSelectedControl"] = selected->name;
                selected->selected = true;
            } else editor->fields["editAddSet"]=selected->name;
        }
        return VMValue("");
    });
    auto moveEditedControl = [getListCtrl](const auto& args, bool front) -> VMValue {
        auto* editor = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!editor) return VMValue("");
        const std::string name = GuiShared::field(*editor, "editSelectedControl");
        auto* selected = getListCtrl(name);
        auto* parent = selected ? selected->parent : nullptr;
        if (!parent) return VMValue("");
        auto& children = parent->children;
        auto it = std::find(children.begin(), children.end(), selected);
        if (it == children.end()) return VMValue("");
        children.erase(it);
        if (front) children.push_back(selected);
        else children.insert(children.begin(), selected);
        return VMValue("");
    };
    tsInstance->registerNative("GuiEditCtrl::bringToFront", [moveEditedControl](const auto& args) -> VMValue {
        return moveEditedControl(args, true);
    });
    tsInstance->registerNative("GuiEditCtrl::pushToBack", [moveEditedControl](const auto& args) -> VMValue {
        return moveEditedControl(args, false);
    });
    auto syncMissionArea=[](ScriptObject* area) {
        if (!area||!Engine::instance().hasGame()) return false;
        const std::string value=area->fields["area"].toString();
        float x=0,y=0,width=0,height=0;
        if (std::sscanf(value.c_str(),"%f %f %f %f",&x,&y,&width,&height)!=4||
            !std::isfinite(x)||!std::isfinite(y)||!std::isfinite(width)||!std::isfinite(height)) return false;
        auto& mission=Engine::instance().game().world().missionArea;
        mission.valid=true; mission.x=x; mission.z=-y; mission.width=width; mission.height=height;
        return true;
    };
    tsInstance->registerNative("MissionAreaEditor::getArea", [](const auto&) -> VMValue {
        ScriptObject* area = ScriptEngine::instance().findObject("MissionArea");
        if (!area) return VMValue("");
        auto it = area->fields.find("area");
        return it == area->fields.end() ? VMValue("768 768 512 512") : it->second;
    });
    tsInstance->registerNative("MissionAreaEditor::setArea", [syncMissionArea](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        ScriptObject* area = ScriptEngine::instance().findObject("MissionArea");
        if (!area) return VMValue("");
        char value[64];
        if (args.size() == 2) {
            int x, y, width, height;
            const std::string rect = args[1].toString();
            if (std::sscanf(rect.c_str(), "%d %d %d %d", &x, &y, &width, &height) != 4) return VMValue("");
            std::snprintf(value, sizeof(value), "%d %d %d %d", x, y, width, height);
        } else if (args.size() >= 5) {
            std::snprintf(value, sizeof(value), "%d %d %d %d", args[1].toInt(), args[2].toInt(),
                          args[3].toInt(), args[4].toInt());
        } else return VMValue("");
        ScriptEngine::instance().setObjectField(area, "area", VMValue(value));
        syncMissionArea(area);
        return VMValue("");
    });
    tsInstance->registerNative("MissionAreaEditor::updateTerrain", [syncMissionArea](const auto&) -> VMValue {
        syncMissionArea(ScriptEngine::instance().findObject("MissionArea"));
        return VMValue("");
    });
    tsInstance->registerNative("MissionAreaEditor::centerWorld", [syncMissionArea](const auto&) -> VMValue {
        ScriptObject* area=ScriptEngine::instance().findObject("MissionArea");
        if (!syncMissionArea(area)) return VMValue("");
        const auto& mission=Engine::instance().game().world().missionArea;
        const float x=mission.x+mission.width*0.5f;
        const float z=mission.z-mission.height*0.5f;
        float floor=Engine::instance().game().world().getFloorHeight(x,10000.0f,z);
        if (floor<-1e8f||!std::isfinite(floor)) floor=0.0f;
        const float altitude=std::max(100.0f,std::max(mission.width,mission.height)*0.35f);
        auto& game=Engine::instance().game();
        game.setFreeCamPos({x,floor+altitude,z+altitude});
        game.setFreeCamTarget({x,floor,z});
        game.setFreeCamActive(true);
        return VMValue("");
    });
    auto readWorldEditorSelection = [](GuiControl* editor) {
        std::vector<int> selection;
        if (!editor) return selection;
        const int count=std::clamp(std::atoi(GuiShared::field(*editor,"worldEditorSelectionCount").c_str()),0,65536);
        selection.reserve((size_t)count);
        for (int i=0;i<count;++i) {
            const int id=std::atoi(GuiShared::field(*editor,("worldEditorSelection"+std::to_string(i)).c_str()).c_str());
            if (id>0) selection.push_back(id);
        }
        return selection;
    };
    auto writeWorldEditorSelection = [](GuiControl* editor, const std::vector<int>& selection) {
        if (!editor) return;
        const int oldCount=std::clamp(std::atoi(GuiShared::field(*editor,"worldEditorSelectionCount").c_str()),0,65536);
        for (int i=0;i<oldCount;++i) editor->fields.erase("worldEditorSelection"+std::to_string(i));
        editor->fields["worldEditorSelectionCount"]=std::to_string(selection.size());
        for (size_t i=0;i<selection.size();++i)
            editor->fields["worldEditorSelection"+std::to_string(i)]=std::to_string(selection[i]);
    };
    auto missionRecordForHandle=[](const std::string& handle) -> ScriptMissionObject* {
        auto& records=ScriptEngine::instance().missionObjects();
        char* end=nullptr;
        const long id=std::strtol(handle.c_str(),&end,10);
        for (auto& record:records)
            if ((end&&*end=='\0'&&id>0&&record.id==id)||lowerName(record.name)==lowerName(handle)) return &record;
        return nullptr;
    };
    auto readSceneSelection=[readWorldEditorSelection,missionRecordForHandle](GuiControl* editor) {
        std::vector<int> selection;
        for (int id:readWorldEditorSelection(editor)) {
            ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str());
            ScriptMissionObject* mission=object?nullptr:missionRecordForHandle(std::to_string(id));
            if ((object&&EngineClasses::isA(object->className,"SceneObject"))||
                (mission&&EngineClasses::isA(mission->className,"SceneObject")))
                selection.push_back(id);
        }
        return selection;
    };
    tsInstance->registerNative("WorldEditor::clearIgnoreList", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString()))
            for (auto it=editor->fields.begin();it!=editor->fields.end();) {
                if (it->first.rfind("worldEditorIgnore:",0)==0) it=editor->fields.erase(it);
                else ++it;
            }
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::ignoreObjClass", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        if (auto* editor=getListCtrl(args[0].toString()))
            for (size_t i=1;i<args.size();++i)
                editor->fields["worldEditorIgnore:"+lowerName(args[i].toString())]="1";
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::getMode", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        return VMValue(editor?GuiShared::field(*editor,"worldEditorMode","move"):std::string());
    });
    tsInstance->registerNative("WorldEditor::setMode", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        if (auto* editor=getListCtrl(args[0].toString())) {
            const std::string mode=lowerName(args[1].toString());
            if (mode=="move"||mode=="rotate"||mode=="scale") editor->fields["worldEditorMode"]=mode;
        }
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::selectObject", [getListCtrl,readWorldEditorSelection,writeWorldEditorSelection](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor||GuiShared::field(*editor,"selectionLocked")=="1") return VMValue("");
        ScriptObject* object=ScriptEngine::instance().findObject(args[1].toString().c_str());
        if (!object||!EngineClasses::isA(object->className,"SceneObject")||
            editor->fields["worldEditorIgnore:"+lowerName(object->className)]=="1") return VMValue("");
        const int id=ScriptEngine::instance().objectId(object);
        auto selection=readWorldEditorSelection(editor);
        if (std::find(selection.begin(),selection.end(),id)==selection.end()) selection.push_back(id);
        writeWorldEditorSelection(editor,selection);
        ScriptEngine::instance().setObjectField(object,"selected",VMValue(1));
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::unselectObject", [getListCtrl,readWorldEditorSelection,writeWorldEditorSelection](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor||GuiShared::field(*editor,"selectionLocked")=="1") return VMValue("");
        ScriptObject* object=ScriptEngine::instance().findObject(args[1].toString().c_str());
        if (!object||!EngineClasses::isA(object->className,"SceneObject")) return VMValue("");
        const int id=ScriptEngine::instance().objectId(object);
        auto selection=readWorldEditorSelection(editor);
        selection.erase(std::remove(selection.begin(),selection.end(),id),selection.end());
        writeWorldEditorSelection(editor,selection);
        ScriptEngine::instance().setObjectField(object,"selected",VMValue(0));
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::clearSelection", [getListCtrl,readSceneSelection,writeWorldEditorSelection](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||GuiShared::field(*editor,"selectionLocked")=="1") return VMValue("");
        for (int id:readSceneSelection(editor)) {
            if (ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str()))
                ScriptEngine::instance().setObjectField(object,"selected",VMValue(0));
        }
        writeWorldEditorSelection(editor,{});
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::getSelectionSize", [getListCtrl,readSceneSelection](const auto& args) -> VMValue {
        return VMValue((int)readSceneSelection(getListCtrl(args.empty()?"":args[0].toString())).size());
    });
    tsInstance->registerNative("WorldEditor::getSelectedObject", [getListCtrl,readSceneSelection](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(-1);
        const auto selection=readSceneSelection(getListCtrl(args[0].toString()));
        const int index=args[1].toInt();
        if (index<0||index>=(int)selection.size()) {
            Console::instance().printf(LogLevel::Error,"WorldEditor::getSelectedObject: index out of range [%d]",index);
            return VMValue(-1);
        }
        return VMValue(selection[(size_t)index]);
    });
    tsInstance->registerNative("WorldEditor::getSelectionCentroid", [getListCtrl,readSceneSelection,missionRecordForHandle](const auto& args) -> VMValue {
        const auto selection=readSceneSelection(getListCtrl(args.empty()?"":args[0].toString()));
        Point3F min{std::numeric_limits<float>::infinity(),std::numeric_limits<float>::infinity(),
                    std::numeric_limits<float>::infinity()};
        Point3F max{-std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity(),
                    -std::numeric_limits<float>::infinity()};
        bool haveBounds=false;
        auto include=[&](const Point3F& lo,const Point3F& hi) {
            min.x=std::min(min.x,lo.x); min.y=std::min(min.y,lo.y); min.z=std::min(min.z,lo.z);
            max.x=std::max(max.x,hi.x); max.y=std::max(max.y,hi.y); max.z=std::max(max.z,hi.z);
            haveBounds=true;
        };
        for (int id:selection) {
            if (ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str())) {
                Point3F lo{},hi{};
                if (!SimContainer::worldBox(object,lo,hi)) {
                    const Point3F p=SimContainer::position(object);
                    lo=hi=p;
                }
                include(lo,hi);
            } else if (ScriptMissionObject* mission=missionRecordForHandle(std::to_string(id));
                       mission&&Engine::instance().hasGame()) {
                Point3F position{};
                if (Engine::instance().game().world().getMissionObjectPosition(mission->name,position))
                    include(position,position);
            }
        }
        Point3F center{};
        if (haveBounds) center={(min.x+max.x)*0.5f,(min.y+max.y)*0.5f,(min.z+max.z)*0.5f};
        char result[96];
        std::snprintf(result,sizeof(result),"%f %f %f",center.x,center.y,center.z);
        return VMValue(result);
    });
    tsInstance->registerNative("WorldEditor::canPasteSelection", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        return VMValue(editor&&s_worldEditorClipboard.count(editor->name)&&
                       !s_worldEditorClipboard[editor->name].empty()?1:0);
    });
    auto setMissionField=[](ScriptMissionObject& object,const std::string& field,const std::string& value) {
        for (auto& [name,current]:object.fields)
            if (lowerName(name)==lowerName(field)) { current=VMValue(value); return; }
        object.fields[field]=VMValue(value);
    };
    tsInstance->registerNative("WorldEditor::copySelection",
        [getListCtrl,readWorldEditorSelection,missionRecordForHandle,setMissionField](const auto& args) -> VMValue {
            auto* editor=getListCtrl(args.empty()?"":args[0].toString());
            if (!editor||!Engine::instance().hasGame()) return VMValue("");
            std::vector<WorldEditorObjectCopy> clipboard;
            auto& world=Engine::instance().game().world();
            Point3F centroid{};
            for (int id:readWorldEditorSelection(editor)) {
                ScriptMissionObject* record=missionRecordForHandle(std::to_string(id));
                ScriptMissionObject copyRecord;
                if (record) copyRecord=*record;
                else {
                    ScriptObject* source=ScriptEngine::instance().findObject(std::to_string(id).c_str());
                    if (!source) continue;
                    copyRecord.className=source->className;
                    copyRecord.name=source->name;
                    copyRecord.fields=source->fields;
                    copyRecord.id=id;
                }
                if (copyRecord.className.empty()||copyRecord.name.empty()) continue;
                auto it=std::find_if(world.objects().begin(),world.objects().end(),[&](const World::WorldObject& object) {
                    return lowerName(object.objectName)==lowerName(copyRecord.name);
                });
                if (it==world.objects().end()) continue;
                char position[96],rotation[128],scale[96];
                std::snprintf(position,sizeof(position),"%g %g %g",it->pos.x,it->pos.y,it->pos.z);
                std::snprintf(rotation,sizeof(rotation),"%g %g %g %g",it->rot.x,it->rot.y,it->rot.z,it->rotAngleDeg);
                std::snprintf(scale,sizeof(scale),"%g %g %g",it->scale.x,it->scale.y,it->scale.z);
                setMissionField(copyRecord,"position",position);
                setMissionField(copyRecord,"rotation",rotation);
                setMissionField(copyRecord,"scale",scale);
                if (!it->shapeName.empty()) setMissionField(copyRecord,"shapeName",it->shapeName);
                WorldEditorObjectCopy item;
                item.worldObject=*it;
                item.missionObject=std::move(copyRecord);
                item.origin=it->pos;
                centroid.x+=it->pos.x; centroid.y+=it->pos.y; centroid.z+=it->pos.z;
                clipboard.push_back(std::move(item));
            }
            if (!clipboard.empty()) {
                centroid.x/=clipboard.size(); centroid.y/=clipboard.size(); centroid.z/=clipboard.size();
                for (auto& item:clipboard) {
                    item.origin.x-=centroid.x; item.origin.y-=centroid.y; item.origin.z-=centroid.z;
                    item.missionObject.fields["selected"]=VMValue(0);
                }
            }
            s_worldEditorClipboard[editor->name]=std::move(clipboard);
            return VMValue("");
        });
    auto pasteWorldEditorSelection=[getListCtrl,writeWorldEditorSelection,missionRecordForHandle,setMissionField]
        (const auto& args,bool drop) -> VMValue {
            auto* editor=getListCtrl(args.empty()?"":args[0].toString());
            if (!editor||!Engine::instance().hasGame()||!s_worldEditorClipboard.count(editor->name)) return VMValue(0);
            const bool selectionLocked=GuiShared::field(*editor,"selectionLocked")=="1";
            const auto clipboard=s_worldEditorClipboard[editor->name];
            if (clipboard.empty()) return VMValue(0);
            Point3F centroid{};
            for (const auto& item:clipboard) {
                centroid.x+=item.worldObject.pos.x; centroid.y+=item.worldObject.pos.y; centroid.z+=item.worldObject.pos.z;
            }
            centroid.x/=clipboard.size(); centroid.y/=clipboard.size(); centroid.z/=clipboard.size();
            auto& game=Engine::instance().game();
            auto toTorquePoint=[](const Point3F& point) { return Point3F{point.x,-point.z,point.y}; };
            const Point3F camera=toTorquePoint(game.getFreeCamPos());
            const Point3F cameraTarget=toTorquePoint(game.getFreeCamTarget());
            const std::string dropType=lowerName(GuiShared::field(*editor,"dropType","screenCenter"));
            const bool applyCameraRotation=drop&&dropType=="atcamerarot";
            MatrixF cameraRotation;
            if (applyCameraRotation) {
                Point3F forward{cameraTarget.x-camera.x,cameraTarget.y-camera.y,cameraTarget.z-camera.z};
                const float forwardLength=std::sqrt(forward.x*forward.x+forward.y*forward.y+forward.z*forward.z);
                if (forwardLength>1e-6f) {
                    forward.x/=forwardLength; forward.y/=forwardLength; forward.z/=forwardLength;
                } else forward={0,1,0};
                Point3F right{forward.y,-forward.x,0};
                const float rightLength=std::sqrt(right.x*right.x+right.y*right.y);
                if (rightLength>1e-6f) right.x/=rightLength,right.y/=rightLength;
                else right={1,0,0};
                const Point3F up{right.y*forward.z,right.z*forward.x-right.x*forward.z,
                                 right.x*forward.y-right.y*forward.x};
                cameraRotation.m[0][0]=right.x;   cameraRotation.m[0][1]=forward.x; cameraRotation.m[0][2]=up.x;
                cameraRotation.m[1][0]=right.y;   cameraRotation.m[1][1]=forward.y; cameraRotation.m[1][2]=up.y;
                cameraRotation.m[2][0]=right.z;   cameraRotation.m[2][1]=forward.z; cameraRotation.m[2][2]=up.z;
            }
            bool toGround=dropType=="toground";
            Point3F target=centroid;
            if (dropType=="atorigin") target={0,0,0};
            else if (dropType=="atcamera"||dropType=="atcamerarot") target=camera;
            else if (dropType=="belowcamera") target={camera.x,camera.y,camera.z-15.0f};
            else if (dropType=="screencenter") {
                Point3F direction{cameraTarget.x-camera.x,cameraTarget.y-camera.y,cameraTarget.z-camera.z};
                const float length=std::sqrt(direction.x*direction.x+direction.y*direction.y+direction.z*direction.z);
                const float projectDistance=std::max(0.0f,std::strtof(
                    GuiShared::field(*editor,"projectDistance","2000").c_str(),nullptr));
                if (length>1e-6f) {
                    const float scale=projectDistance/length;
                    const Point3F end{camera.x+direction.x*scale,camera.y+direction.y*scale,
                                      camera.z+direction.z*scale};
                    SimContainer::RayInfo hit;
                    target=SimContainer::castRay(camera,end,0xFFFFFFFFu,hit)?hit.point:camera;
                } else target=camera;
            }
            if (args.size()>=4) target={args[1].toFloat(),args[2].toFloat(),args[3].toFloat()};
            else if (args.size()==2) {
                const std::string text=args[1].toString();
                Point3F parsed{};
                if (std::sscanf(text.c_str(),"%f %f %f",&parsed.x,&parsed.y,&parsed.z)==3) target=parsed;
            }
            auto& world=game.world();
            std::vector<int> pasted;
            for (const auto& item:clipboard) {
                ScriptMissionObject record=item.missionObject;
                std::string name;
                do { name="WorldEditorCopy"+std::to_string(++s_worldEditorCopySerial); }
                while (ScriptEngine::instance().findObject(name.c_str())||
                       std::any_of(ScriptEngine::instance().missionObjects().begin(),ScriptEngine::instance().missionObjects().end(),
                           [&](const ScriptMissionObject& existing) { return lowerName(existing.name)==lowerName(name); }));
                record.name=name;
                Point3F origin=item.origin;
                Point3F rotationAxis=item.worldObject.rot;
                float rotationAngle=item.worldObject.rotAngleDeg;
                if (applyCameraRotation) {
                    origin=cameraRotation.transformNormal(origin);
                    MatrixF sourceRotation;
                    sourceRotation.setRotationAxis(rotationAxis,-Math::DEG2RAD(rotationAngle));
                    const QuatF rotation=QuatF::fromMatrix(cameraRotation*sourceRotation);
                    const float vectorLength=std::sqrt(rotation.x*rotation.x+rotation.y*rotation.y+rotation.z*rotation.z);
                    if (vectorLength>1e-6f) {
                        rotationAxis={rotation.x/vectorLength,rotation.y/vectorLength,rotation.z/vectorLength};
                        rotationAngle=-Math::RAD2DEG(2.0f*std::acos(std::clamp(rotation.w,-1.0f,1.0f)));
                    } else rotationAngle=0.0f;
                }
                Point3F position{target.x+origin.x,target.y+origin.y,target.z+origin.z};
                if (toGround) {
                    Point3F enginePosition=Math::torquePointToYUp(position);
                    const float floor=world.getFloorHeight(enginePosition.x,enginePosition.y+10000.0f,enginePosition.z);
                    if (floor>-1e8f) {
                        enginePosition.y=floor;
                        position={enginePosition.x,-enginePosition.z,enginePosition.y};
                    }
                }
                char p[96],r[96],s[96];
                std::snprintf(p,sizeof(p),"%g %g %g",position.x,position.y,position.z);
                 std::snprintf(r,sizeof(r),"%g %g %g %g",rotationAxis.x,rotationAxis.y,
                               rotationAxis.z,rotationAngle);
                std::snprintf(s,sizeof(s),"%g %g %g",item.worldObject.scale.x,item.worldObject.scale.y,item.worldObject.scale.z);
                setMissionField(record,"position",p);
                setMissionField(record,"rotation",r);
                setMissionField(record,"scale",s);
                record.fields.erase("selected");
                if (!world.createMissionObjectCopy(item.worldObject,record)) continue;
                if (auto* created=missionRecordForHandle(name)) pasted.push_back(created->id);
            }
            if (!selectionLocked) {
                writeWorldEditorSelection(editor,pasted);
                for (int id:pasted)
                    if (auto* created=missionRecordForHandle(std::to_string(id)))
                        created->fields["selected"]=VMValue(1);
            }
            return VMValue((int)pasted.size());
        };
    tsInstance->registerNative("WorldEditor::pasteSelection", [pasteWorldEditorSelection](const auto& args) {
        pasteWorldEditorSelection(args,false);
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::dropSelection",
        [getListCtrl,readSceneSelection,missionRecordForHandle](const auto& args) -> VMValue {
            auto* editor=getListCtrl(args.empty()?"":args[0].toString());
            if (!editor||!Engine::instance().hasGame()) return VMValue("");
            const auto selection=readSceneSelection(editor);
            if (selection.empty()) return VMValue("");
            auto& game=Engine::instance().game();
            auto& world=game.world();
            auto toTorquePoint=[](const Point3F& point) { return Point3F{point.x,-point.z,point.y}; };
            const Point3F camera=toTorquePoint(game.getFreeCamPos());
            const Point3F cameraTarget=toTorquePoint(game.getFreeCamTarget());
            const std::string dropType=lowerName(GuiShared::field(*editor,"dropType","atcentroid"));
            Point3F centroid{};
            VMValue centroidValue;
            if (Engine::instance().script().ts()->callObjectMethod(editor->name,"getSelectionCentroid",{},&centroidValue))
                std::sscanf(centroidValue.toString().c_str(),"%f %f %f",&centroid.x,&centroid.y,&centroid.z);
            Point3F target=centroid;
            if (dropType=="atorigin") target={0,0,0};
            else if (dropType=="atcamera"||dropType=="atcamerarot") target=camera;
            else if (dropType=="belowcamera") target={camera.x,camera.y,camera.z-15.0f};
            else if (dropType=="screencenter") {
                Point3F direction{cameraTarget.x-camera.x,cameraTarget.y-camera.y,cameraTarget.z-camera.z};
                const float length=std::sqrt(direction.x*direction.x+direction.y*direction.y+direction.z*direction.z);
                if (length>1e-6f) {
                    const float distance=std::max(0.0f,std::strtof(
                        GuiShared::field(*editor,"projectDistance","2000").c_str(),nullptr));
                    direction={direction.x/length,direction.y/length,direction.z/length};
                    SimContainer::RayInfo hit;
                    const Point3F end{camera.x+direction.x*distance,camera.y+direction.y*distance,
                                      camera.z+direction.z*distance};
                    target=SimContainer::castRay(camera,end,0xFFFFFFFFu,hit)?hit.point:camera;
                } else target=camera;
            }
            const bool rotate=dropType=="atcamerarot";
            MatrixF cameraRotation;
            if (rotate) {
                Point3F forward{cameraTarget.x-camera.x,cameraTarget.y-camera.y,cameraTarget.z-camera.z};
                const float length=std::sqrt(forward.x*forward.x+forward.y*forward.y+forward.z*forward.z);
                if (length>1e-6f) forward={forward.x/length,forward.y/length,forward.z/length};
                else forward={0,1,0};
                Point3F right{forward.y,-forward.x,0};
                const float rightLength=std::sqrt(right.x*right.x+right.y*right.y);
                if (rightLength>1e-6f) right={right.x/rightLength,right.y/rightLength,0};
                else right={1,0,0};
                const Point3F up{right.y*forward.z,right.z*forward.x-right.x*forward.z,
                                 right.x*forward.y-right.y*forward.x};
                cameraRotation.m[0][0]=right.x; cameraRotation.m[0][1]=forward.x; cameraRotation.m[0][2]=up.x;
                cameraRotation.m[1][0]=right.y; cameraRotation.m[1][1]=forward.y; cameraRotation.m[1][2]=up.y;
                cameraRotation.m[2][0]=right.z; cameraRotation.m[2][1]=forward.z; cameraRotation.m[2][2]=up.z;
            }
            for (int id:selection) {
                ScriptMissionObject* record=missionRecordForHandle(std::to_string(id));
                if (!record) continue;
                const auto it=std::find_if(world.objects().begin(),world.objects().end(),[&](const World::WorldObject& object) {
                    return lowerName(object.objectName)==lowerName(record->name);
                });
                if (it==world.objects().end()) continue;
                Point3F position=it->pos;
                Point3F rotationAxis=it->rot;
                float rotationAngle=it->rotAngleDeg;
                if (rotate) {
                    const Point3F offset{position.x-centroid.x,position.y-centroid.y,position.z-centroid.z};
                    const Point3F rotated=cameraRotation.transformNormal(offset);
                    position={target.x+rotated.x,target.y+rotated.y,target.z+rotated.z};
                    MatrixF sourceRotation;
                    sourceRotation.setRotationAxis(rotationAxis,-Math::DEG2RAD(rotationAngle));
                    const QuatF combined=QuatF::fromMatrix(cameraRotation*sourceRotation);
                    const float qLength=std::sqrt(combined.x*combined.x+combined.y*combined.y+combined.z*combined.z);
                    if (qLength>1e-6f) {
                        rotationAxis={combined.x/qLength,combined.y/qLength,combined.z/qLength};
                        rotationAngle=-Math::RAD2DEG(2.0f*std::acos(std::clamp(combined.w,-1.0f,1.0f)));
                    } else rotationAngle=0.0f;
                } else if (dropType!="toground") {
                    position={target.x+position.x-centroid.x,target.y+position.y-centroid.y,
                              target.z+position.z-centroid.z};
                } else {
                    Point3F enginePosition=Math::torquePointToYUp(position);
                    const float floor=world.getFloorHeight(enginePosition.x,enginePosition.y+10000.0f,enginePosition.z);
                    if (floor>-1e8f&&std::isfinite(floor)) {
                        enginePosition.y=floor;
                        position={enginePosition.x,-enginePosition.z,enginePosition.y};
                    }
                }
                char transform[160];
                std::snprintf(transform,sizeof(transform),"%g %g %g %g %g %g %g",position.x,position.y,position.z,
                              rotationAxis.x,rotationAxis.y,rotationAxis.z,rotationAngle);
                world.setMissionObjectTransform(record->name,transform);
            }
            return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::cutSelection",
        [getListCtrl,readWorldEditorSelection,writeWorldEditorSelection](const auto& args) -> VMValue {
            auto* editor=getListCtrl(args.empty()?"":args[0].toString());
            if (!editor||!Engine::instance().hasGame()) return VMValue(0);
            Engine::instance().script().ts()->callFunction("WorldEditor::copySelection",{VMValue(editor->name)});
            const int copied=s_worldEditorClipboard.count(editor->name)&&!s_worldEditorClipboard[editor->name].empty()?1:0;
            const auto selection=readWorldEditorSelection(editor);
            int removed=0;
            for (int id:selection) {
                ScriptMissionObject* record=nullptr;
                for (auto& candidate:ScriptEngine::instance().missionObjects())
                    if (candidate.id==id) { record=&candidate; break; }
                if (!record) continue;
                const std::string name=record->name;
                if (Engine::instance().game().world().deleteMissionObject(name)) ++removed;
            }
            writeWorldEditorSelection(editor,{});
            return VMValue(copied?removed:0);
        });
    tsInstance->registerNative("WorldEditor::hideSelection", [getListCtrl,readSceneSelection](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        const bool hide=args[1].toBool();
        for (int id:readSceneSelection(getListCtrl(args[0].toString())))
            if (ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str())) {
                if (auto* shape=dynamic_cast<ShapeBase*>(object->engine.get());shape&&shape->hidden!=hide) {
                    shape->hidden=hide;
                    shape->setMaskBits(ShapeBase::CloakMask);
                }
                if (Engine::instance().hasGame())
                    Engine::instance().game().world().setMissionObjectHidden(object->name,hide);
                object->fields["hidden"]=VMValue(hide?1:0);
            }
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::lockSelection", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString())) editor->fields["selectionLocked"]=args[1].toBool()?"1":"0";
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::redirectConsole", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString()))
                editor->fields["worldEditorRedirectConsole"]=std::to_string(args[1].toInt());
        return VMValue("");
    });
    auto captureWorldEditorSelection = [readWorldEditorSelection,missionRecordForHandle](GuiControl* editor) {
        WorldEditorSnapshot snapshot;
        if (!editor||!Engine::instance().hasGame()) return snapshot;
        auto& world=Engine::instance().game().world();
        for (int id:readWorldEditorSelection(editor)) {
            ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str());
            ScriptMissionObject* mission=object?nullptr:missionRecordForHandle(std::to_string(id));
            if (!object&&!mission) continue;
            std::string transform;
            const std::string name=object?object->name:mission->name;
            if (world.getMissionObjectTransform(name,transform)) {
                WorldEditorSnapshot::State state;
                state.name=name;
                state.transform=std::move(transform);
                 state.hasScale=world.getMissionObjectScale(name,state.scale);
                snapshot.objects.push_back(std::move(state));
            }
        }
        return snapshot;
    };
    auto applyWorldEditorSnapshot = [](const WorldEditorSnapshot& snapshot) {
        if (!Engine::instance().hasGame()) return;
        auto& world=Engine::instance().game().world();
        for (const auto& object:snapshot.objects) {
            world.setMissionObjectTransform(object.name,object.transform);
            if (object.hasScale) world.setMissionObjectScale(object.name,object.scale);
        }
    };
    tsInstance->registerNative("WorldEditor::addUndoState", [getListCtrl,captureWorldEditorSelection](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||!Engine::instance().hasGame()) return VMValue("");
        auto& history=s_worldEditorHistory[editor->name];
        history.undo.push_back(captureWorldEditorSelection(editor));
        const int limit=std::max(0,std::atoi(GuiShared::field(*editor,"undoLimit","40").c_str()));
        if ((int)history.undo.size()>limit) history.undo.erase(history.undo.begin());
        history.redo.clear();
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::undo", [getListCtrl,captureWorldEditorSelection,applyWorldEditorSnapshot](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||!Engine::instance().hasGame()) return VMValue("");
        auto& history=s_worldEditorHistory[editor->name];
        if (history.undo.empty()) return VMValue("");
        history.redo.push_back(captureWorldEditorSelection(editor));
        WorldEditorSnapshot snapshot=std::move(history.undo.back());
        history.undo.pop_back();
        applyWorldEditorSnapshot(snapshot);
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::redo", [getListCtrl,captureWorldEditorSelection,applyWorldEditorSnapshot](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||!Engine::instance().hasGame()) return VMValue("");
        auto& history=s_worldEditorHistory[editor->name];
        if (history.redo.empty()) return VMValue("");
        history.undo.push_back(captureWorldEditorSelection(editor));
        WorldEditorSnapshot snapshot=std::move(history.redo.back());
        history.redo.pop_back();
        applyWorldEditorSnapshot(snapshot);
        return VMValue("");
    });
    tsInstance->registerNative("WorldEditor::deleteSelection", [getListCtrl,readSceneSelection,writeWorldEditorSelection](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||GuiShared::field(*editor,"selectionLocked")=="1") return VMValue("");
        const auto selection=readSceneSelection(editor);
        for (int id:selection)
            if (ScriptObject* object=ScriptEngine::instance().findObject(std::to_string(id).c_str())) {
                const std::string name=object->name;
                if (Engine::instance().hasGame()) Engine::instance().game().world().deleteMissionObject(name);
                ScriptEngine::instance().deleteScriptObject(name);
            }
        writeWorldEditorSelection(editor,{});
        return VMValue("");
    });
    const std::vector<std::string> terrainEditorActions={
        "select", "softSelect", "outlineSelect", "raiseHeight", "lowerHeight", "setHeight",
        "setEmpty", "clearEmpty", "scaleHeight", "brushAdjustHeight", "adjustHeight",
        "flattenHeight", "smoothHeight", "setMaterialGroup", "setModified", "clearModified"};
    tsInstance->registerNative("TerrainEditor::attachTerrain", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor) return VMValue("");
        ScriptObject* terrain = nullptr;
        if (args.size() > 1) {
            terrain = ScriptEngine::instance().findObject(args[1].toString().c_str());
            if (!terrain) {
                const int id = args[1].toInt();
                for (const auto& mission : ScriptEngine::instance().missionObjects())
                    if (mission.id == id && EngineClasses::isA(mission.className,"TerrainBlock")) {
                        terrain = ScriptEngine::instance().findObject(mission.name.c_str());
                        break;
                    }
            }
        } else {
            for (const auto& mission : ScriptEngine::instance().missionObjects())
                if (EngineClasses::isA(mission.className,"TerrainBlock")) {
                    terrain = ScriptEngine::instance().findObject(mission.name.c_str());
                    if (terrain) break;
                }
            // A running mission's terrain: the first TerrainBlock object.
            if (!terrain) {
                int best = 0;
                for (const auto& [key, object] : ScriptEngine::instance().objects)
                    if (object && EngineClasses::isA(object->className,"TerrainBlock")) {
                        const int id = ScriptEngine::instance().objectId(object);
                        if (!terrain || id < best) { terrain = object; best = id; }
                    }
            }
        }
        if (!terrain || !EngineClasses::isA(terrain->className,"TerrainBlock")) {
            editor->fields.erase("terrainEditorTerrain");
            Console::instance().printf(LogLevel::Error,
                "TerrainEditor::attachTerrain: TerrainBlock was not found");
            return VMValue("");
        }
        editor->fields["terrainEditorTerrain"] = ScriptEngine::instance().objectKey(terrain);
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::setBrushPos", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor) return VMValue("");
        int x=0,y=0;
        if (args.size()>=3) x=args[1].toInt(),y=args[2].toInt();
        else {
            const std::string value=args[1].toString();
            if (std::sscanf(value.c_str(),"%d %d",&x,&y)!=2) return VMValue("");
        }
        editor->fields["terrainEditorBrushX"]=std::to_string(x);
        editor->fields["terrainEditorBrushY"]=std::to_string(y);
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::getBrushPos", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor) return VMValue("0 0");
        return VMValue(GuiShared::field(*editor,"terrainEditorBrushX","0")+" "+
                       GuiShared::field(*editor,"terrainEditorBrushY","0"));
    });
    tsInstance->registerNative("TerrainEditor::setBrushSize", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=3)
            if (auto* editor=getListCtrl(args[0].toString())) {
                const int x=args[1].toInt(),y=args[2].toInt();
                if (x<1||x>40||y<1||y>40) {
                    Console::instance().printf(LogLevel::Error,
                        "TerrainEditor::setBrushSize: invalid brush dimension [1-40]");
                    return VMValue("");
                }
                editor->fields["terrainEditorBrushWidth"]=std::to_string(x);
                editor->fields["terrainEditorBrushHeight"]=std::to_string(y);
            }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::setBrushType", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString())) {
                const std::string type=lowerName(args[1].toString());
                if (type=="box"||type=="ellipse"||type=="selection")
                    editor->fields["terrainEditorBrushType"]=type;
            }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::setAction", [getListCtrl,terrainEditorActions](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString())) {
                const std::string requested=lowerName(args[1].toString());
                auto action=std::find_if(terrainEditorActions.begin(),terrainEditorActions.end(),
                    [&requested](const std::string& name) { return lowerName(name)==requested; });
                if (action!=terrainEditorActions.end()) {
                    editor->fields["terrainEditorCurrentAction"]=*action;
                    editor->fields["terrainEditorProcessUsesBrush"]=
                        (*action=="outlineSelect"||*action=="adjustHeight")?"0":"1";
                }
            }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::getCurrentAction", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        return VMValue(editor?GuiShared::field(*editor,"terrainEditorCurrentAction","select"):std::string());
    });
    tsInstance->registerNative("TerrainEditor::getNumActions", [getListCtrl,terrainEditorActions](const auto& args) -> VMValue {
        return VMValue(getListCtrl(args.empty()?"":args[0].toString())?(int)terrainEditorActions.size():0);
    });
    tsInstance->registerNative("TerrainEditor::getActionName", [getListCtrl,terrainEditorActions](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        const int index=args[1].toInt();
        return VMValue(editor&&index>=0&&index<(int)terrainEditorActions.size()?terrainEditorActions[(size_t)index]:std::string());
    });
    tsInstance->registerNative("TerrainEditor::processAction", [getListCtrl,terrainEditorActions](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor) return VMValue("");
        const std::string action=lowerName(args.size()>1
            ? args[1].toString() : GuiShared::field(*editor,"terrainEditorCurrentAction","select"));
        if (std::none_of(terrainEditorActions.begin(),terrainEditorActions.end(),
                         [&action](const std::string& name) { return lowerName(name)==action; }))
            return VMValue("");
        if (GuiShared::field(*editor,"terrainEditorTerrain").empty()) return VMValue("");
        if (!Engine::instance().hasGame()) return VMValue("");
        auto& world=Engine::instance().game().world();
        TerrainBlock* terrain=world.terrain();
        if (!terrain||!terrain->loaded||terrain->size<2||terrain->heights.size()!=(size_t)terrain->size*terrain->size)
            return VMValue("");
        const bool processUsesBrush=GuiShared::field(*editor,"processUsesBrush","0")=="1";
        struct SelectionSample { int x=0,y=0; float weight=1.0f; bool primary=true; };
        std::vector<SelectionSample> selection;
        const int selectionCount=std::clamp(std::atoi(
            GuiShared::field(*editor,"terrainEditorSelectionCount","0").c_str()),0,65536);
        for (int i=0;i<selectionCount;++i) {
            SelectionSample sample;
            const std::string selectionField="terrainEditorSelection"+std::to_string(i);
            const std::string encoded=GuiShared::field(*editor,selectionField.c_str());
            int primary=1;
            const int parsed=std::sscanf(encoded.c_str(),"%d %d %f %d",&sample.x,&sample.y,
                                         &sample.weight,&primary);
            if (parsed<2) continue;
            if (parsed<3) sample.weight=1.0f;
            sample.primary=parsed<4||primary!=0;
            if (!std::isfinite(sample.weight)) continue;
            sample.x=std::clamp(sample.x,0,terrain->size-1);
            sample.y=std::clamp(sample.y,0,terrain->size-1);
            selection.push_back(sample);
        }
        const bool setEmpty=action=="setempty";
        const bool clearEmpty=action=="clearempty";
        const bool setModified=action=="setmodified";
        const bool clearModified=action=="clearmodified";
        const bool setMaterialGroup=action=="setmaterialgroup";
        const bool heightAction=action.find("raise")!=std::string::npos||action.find("lower")!=std::string::npos||
            action.find("smooth")!=std::string::npos||action.find("flatten")!=std::string::npos||
            action=="setheight"||action=="scaleheight";
        if (!setModified&&!clearModified&&!setMaterialGroup&&!heightAction&&!setEmpty&&!clearEmpty) {
            if (action!="softselect") return VMValue("");
            const float radius=std::max(0.0f,std::strtof(
                GuiShared::field(*editor,"softSelectRadius","0").c_str(),nullptr));
            if (!std::isfinite(radius)||radius<=0.0f) return VMValue("");
            if (processUsesBrush&&selection.empty()) {
                const float cx=std::strtof(GuiShared::field(*editor,"terrainEditorBrushX","0").c_str(),nullptr);
                const float cy=std::strtof(GuiShared::field(*editor,"terrainEditorBrushY","0").c_str(),nullptr);
                const float rx=std::max(0.5f,std::strtof(GuiShared::field(*editor,"terrainEditorBrushWidth","1").c_str(),nullptr)*0.5f);
                const float ry=std::max(0.5f,std::strtof(GuiShared::field(*editor,"terrainEditorBrushHeight","1").c_str(),nullptr)*0.5f);
                const std::string brushType=lowerName(GuiShared::field(*editor,"terrainEditorBrushType","ellipse"));
                for (int y=std::max(0,(int)std::floor(cy-ry));y<=std::min(terrain->size-1,(int)std::ceil(cy+ry));++y)
                    for (int x=std::max(0,(int)std::floor(cx-rx));x<=std::min(terrain->size-1,(int)std::ceil(cx+rx));++x) {
                        const float dx=(x-cx)/rx,dy=(y-cy)/ry;
                        if (brushType!="box"&&dx*dx+dy*dy>1.0f) continue;
                        selection.push_back({x,y,1.0f,true});
                    }
            }
            if (selection.empty()) return VMValue("");
            const float square=std::max(0.001f,terrain->squareSize);
            std::vector<float> filter;
            std::istringstream filterValues(GuiShared::field(*editor,"softSelectFilter",
                "1.000000 0.833333 0.666667 0.500000 0.333333 0.166667 0.000000"));
            float filterValue=0.0f;
            while (filterValues>>filterValue) if (std::isfinite(filterValue)) filter.push_back(filterValue);
            if (filter.empty()) filter={1.0f,0.0f};
            auto weightAt=[&](float t) {
                t=std::clamp(t,0.0f,1.0f);
                const float where=t*(filter.size()-1);
                const size_t index=std::min((size_t)where,filter.size()-1);
                const size_t next=std::min(index+1,filter.size()-1);
                return filter[index]+(filter[next]-filter[index])*(where-index);
            };
            const size_t originalCount=selection.size();
            for (size_t i=0;i<originalCount;++i) if (selection[i].primary) {
                selection[i].weight=weightAt(0.0f);
                const int extent=(int)std::ceil(radius/square);
                for (int y=selection[i].y-extent;y<=selection[i].y+extent;++y)
                    for (int x=selection[i].x-extent;x<=selection[i].x+extent;++x) {
                        if (x<0||y<0||x>=terrain->size||y>=terrain->size) continue;
                        const float distance=std::hypot((x-selection[i].x)*square,(y-selection[i].y)*square);
                        if (distance>radius) continue;
                        const float weight=weightAt(distance/radius);
                        auto found=std::find_if(selection.begin(),selection.end(),[&](const SelectionSample& s) {
                            return s.x==x&&s.y==y;
                        });
                        if (found==selection.end()) selection.push_back({x,y,weight,false});
                        else if (!found->primary&&found->weight<weight) found->weight=weight;
                    }
            }
            editor->fields["terrainEditorSelectionCount"]=std::to_string(selection.size());
            for (size_t i=0;i<selection.size();++i) {
                char sample[96];
                std::snprintf(sample,sizeof(sample),"%d %d %.6f %d",selection[i].x,selection[i].y,
                              selection[i].weight,selection[i].primary?1:0);
                editor->fields["terrainEditorSelection"+std::to_string(i)]=sample;
            }
            return VMValue("");
        }
        if (!processUsesBrush&&selection.empty()) return VMValue("");
        float centerX=std::strtof(GuiShared::field(*editor,"terrainEditorBrushX","0").c_str(),nullptr);
        float centerY=std::strtof(GuiShared::field(*editor,"terrainEditorBrushY","0").c_str(),nullptr);
        const float rawWidth=std::strtof(GuiShared::field(*editor,"terrainEditorBrushWidth","1").c_str(),nullptr);
        const float rawHeight=std::strtof(GuiShared::field(*editor,"terrainEditorBrushHeight","1").c_str(),nullptr);
        const float amount=std::strtof(GuiShared::field(*editor,"terrainEditorActionValue","1").c_str(),nullptr);
        if (!std::isfinite(centerX)||!std::isfinite(centerY)||!std::isfinite(rawWidth)||
            !std::isfinite(rawHeight)||!std::isfinite(amount)) return VMValue("");
        centerX=std::clamp(centerX,0.0f,(float)terrain->size-1.0f);
        centerY=std::clamp(centerY,0.0f,(float)terrain->size-1.0f);
        const std::string brush=lowerName(GuiShared::field(*editor,"terrainEditorBrushType","ellipse"));
        TerrainEditorSnapshot before{terrain->size,terrain->heights,terrain->emptySquares,
                                    terrain->modifiedSquares,terrain->materialGroups,
                                    terrain->splatPixels0,terrain->splatPixels1};
        bool changed=false;
        if (!processUsesBrush) {
            const size_t squareCount=(size_t)terrain->size*terrain->size;
            if ((setEmpty||clearEmpty)&&terrain->emptySquares.size()!=squareCount)
                terrain->emptySquares.assign(squareCount,0);
            if ((setModified||clearModified||setMaterialGroup||heightAction)&&
                terrain->modifiedSquares.size()!=squareCount) terrain->modifiedSquares.assign(squareCount,0);
            if (setMaterialGroup&&terrain->materialGroups.size()!=squareCount)
                terrain->materialGroups.assign(squareCount,0);
            const int group=std::clamp(std::atoi(GuiShared::field(*editor,"terrainEditorMaterialGroup",
                GuiShared::field(*editor,"materialGroup",GuiShared::field(*editor,"terrainEditorActionValue","0"))).c_str()),0,255);
            float primaryAverage=0.0f;
            int primaryCount=0;
            if (action=="flattenheight") for (const SelectionSample& sample:selection)
                if (sample.primary) {
                    primaryAverage+=terrain->heights[(size_t)sample.y*terrain->size+sample.x];
                    ++primaryCount;
                }
            if (primaryCount) primaryAverage/=primaryCount;
            float smoothAverage=0.0f;
            if (action=="smoothheight") {
                for (const SelectionSample& sample:selection)
                    smoothAverage+=terrain->heights[(size_t)sample.y*terrain->size+sample.x];
                smoothAverage/=selection.size();
            }
            const float smoothFactor=std::clamp(std::strtof(
                GuiShared::field(*editor,"terrainEditorSmoothFactor",
                    GuiShared::field(*editor,"smoothFactor",GuiShared::field(*editor,"terrainEditorActionValue","1"))).c_str(),nullptr),
                0.0f,1.0f);
            for (const SelectionSample& sample:selection) {
                const size_t index=(size_t)sample.y*terrain->size+sample.x;
                if (setEmpty||clearEmpty) {
                    const uint8_t value=setEmpty?1:0;
                    if (terrain->emptySquares[index]!=value) {
                        terrain->emptySquares[index]=value;
                        terrain->modifiedSquares[index]=1;
                        changed=true;
                    }
                } else if (setModified||clearModified) {
                    const uint8_t value=setModified?1:0;
                    if (terrain->modifiedSquares[index]!=value) {
                        terrain->modifiedSquares[index]=value;
                        changed=true;
                    }
                } else if (setMaterialGroup) {
                    if (terrain->materialGroups[index]!=(uint8_t)group||!terrain->modifiedSquares[index]) {
                        terrain->materialGroups[index]=(uint8_t)group;
                        terrain->modifiedSquares[index]=1;
                        changed=true;
                    }
                } else {
                    float& height=terrain->heights[index];
                    const float old=height;
                    if (action=="raiseheight") height+=amount*sample.weight;
                    else if (action=="lowerheight") height-=amount*sample.weight;
                    else if (action=="setheight") height=std::strtof(
                        GuiShared::field(*editor,"terrainEditorSetHeightValue",
                            GuiShared::field(*editor,"setHeightVal",GuiShared::field(*editor,"terrainEditorActionValue","1"))).c_str(),nullptr);
                    else if (action=="scaleheight") height*=std::strtof(
                        GuiShared::field(*editor,"terrainEditorScaleValue",
                            GuiShared::field(*editor,"scaleVal",GuiShared::field(*editor,"terrainEditorActionValue","1"))).c_str(),nullptr);
                    else if (action=="flattenheight"&&primaryCount)
                        height=sample.primary?primaryAverage:height+(primaryAverage-height)*sample.weight;
                    else if (action=="smoothheight") height+=(smoothAverage-height)*smoothFactor*sample.weight;
                    height=std::clamp(height,0.0f,2047.0f);
                    if (height!=old) {
                        terrain->modifiedSquares[index]=1;
                        changed=true;
                    }
                }
            }
            if (!changed) return VMValue("");
            auto& history=s_terrainEditorHistory[lowerName(editor->name)];
            history.undo.push_back(std::move(before));
            const int undoLimit=std::clamp(std::atoi(GuiShared::field(*editor,"undoLimit","40").c_str()),1,256);
            if ((int)history.undo.size()>undoLimit) history.undo.erase(history.undo.begin());
            history.redo.clear();
            for (auto& mesh:terrain->meshes) mesh.destroy();
            terrain->meshes.clear();
            terrain->lightmap.destroy();
            terrain->lightmapNdotL.clear();
            terrain->lightmapSize=0;
            terrain->generateMesh();
            editor->fields["terrainEditorModified"]="1";
            editor->fields["terrainEditorModifiedSquareCount"]=std::to_string(
                std::count(terrain->modifiedSquares.begin(),terrain->modifiedSquares.end(),uint8_t(1)));
            const int processed=std::max(0,std::atoi(GuiShared::field(*editor,"terrainEditorProcessedActions").c_str()));
            editor->fields["terrainEditorProcessedActions"]=std::to_string(processed+1);
            return VMValue("");
        }
        if (setEmpty||clearEmpty) {
            const size_t squares=(size_t)terrain->size*terrain->size;
            if (terrain->emptySquares.size()!=squares) terrain->emptySquares.assign(squares,0);
            if (terrain->modifiedSquares.size()!=squares) terrain->modifiedSquares.assign(squares,0);
            const float rx=std::clamp(rawWidth,1.0f,(float)terrain->size*2.0f)*0.5f;
            const float ry=std::clamp(rawHeight,1.0f,(float)terrain->size*2.0f)*0.5f;
            for (int y=std::max(0,(int)std::floor(centerY-ry));
                 y<=std::min(terrain->size-1,(int)std::ceil(centerY+ry));++y)
                for (int x=std::max(0,(int)std::floor(centerX-rx));
                     x<=std::min(terrain->size-1,(int)std::ceil(centerX+rx));++x) {
                    const float dx=(x-centerX)/rx,dy=(y-centerY)/ry;
                    if (brush!="box"&&dx*dx+dy*dy>1.0f) continue;
                    const size_t index=(size_t)y*terrain->size+x;
                    const uint8_t value=setEmpty?1:0;
                    if (terrain->emptySquares[index]!=value) {
                        terrain->emptySquares[index]=value;
                        terrain->modifiedSquares[index]=1;
                        changed=true;
                    }
                }
        } else if (setModified||clearModified||setMaterialGroup) {
            const size_t squares=(size_t)terrain->size*terrain->size;
            if (terrain->modifiedSquares.size()!=squares) terrain->modifiedSquares.assign(squares,0);
            if (setMaterialGroup&&terrain->materialGroups.size()!=squares) terrain->materialGroups.assign(squares,0);
            int group=std::clamp(std::atoi(GuiShared::field(*editor,"terrainEditorMaterialGroup",
                GuiShared::field(*editor,"materialGroup",GuiShared::field(*editor,"terrainEditorActionValue","0"))).c_str()),0,255);
            if (setMaterialGroup) {
                int layer=std::atoi(GuiShared::field(*editor,"terrainEditorMaterialIndex","-1").c_str());
                if (layer<0) {
                    const std::string wanted=lowerName(GuiShared::field(*editor,"terrainEditorLoneBaseMaterial"));
                    for (size_t i=0;i<terrain->textureNames.size();++i)
                        if (lowerName(terrain->textureNames[i])==wanted) { layer=(int)i; break; }
                }
                if (layer<0||layer>=(int)terrain->textureNames.size()) return VMValue("");
                group=layer;
                changed=TerrainRegisters::paintMaterialBrush(terrain->splatPixels0,terrain->splatPixels1,
                    terrain->size,layer,centerX,centerY,rawWidth,rawHeight,amount,brush,false);
                if (changed) {
                    terrain->splatMap.loadRaw(terrain->splatPixels0.data(),terrain->size,terrain->size,4);
                    if (terrain->splatPixels1.size()==squares*4)
                        terrain->splatMap2.loadRaw(terrain->splatPixels1.data(),terrain->size,terrain->size,4);
                }
            }
            const float rx=std::clamp(rawWidth,1.0f,(float)terrain->size*2.0f)*0.5f;
            const float ry=std::clamp(rawHeight,1.0f,(float)terrain->size*2.0f)*0.5f;
            for (int y=std::max(0,(int)std::floor(centerY-ry));
                 y<=std::min(terrain->size-1,(int)std::ceil(centerY+ry));++y)
                for (int x=std::max(0,(int)std::floor(centerX-rx));
                     x<=std::min(terrain->size-1,(int)std::ceil(centerX+rx));++x) {
                    const float dx=(x-centerX)/rx,dy=(y-centerY)/ry;
                    if (brush!="box"&&dx*dx+dy*dy>1.0f) continue;
                    const size_t index=(size_t)y*terrain->size+x;
                    if (setMaterialGroup) {
                        if (terrain->materialGroups[index]!=(uint8_t)group||!terrain->modifiedSquares[index]) {
                            terrain->materialGroups[index]=(uint8_t)group;
                            terrain->modifiedSquares[index]=1;
                            changed=true;
                        }
                    } else {
                        const uint8_t value=setModified?1:0;
                        if (terrain->modifiedSquares[index]!=value) {
                            terrain->modifiedSquares[index]=value;
                            changed=true;
                        }
                    }
                }
        } else {
            changed=TerrainRegisters::applyHeightBrush(terrain->heights,terrain->size,action,centerX,centerY,
                                                        rawWidth,rawHeight,amount,brush);
            if (changed) {
                if (terrain->modifiedSquares.size()!=(size_t)terrain->size*terrain->size)
                    terrain->modifiedSquares.assign((size_t)terrain->size*terrain->size,0);
                std::fill(terrain->modifiedSquares.begin(),terrain->modifiedSquares.end(),1);
            }
        }
        if (!changed) return VMValue("");
        auto& history=s_terrainEditorHistory[lowerName(editor->name)];
        history.undo.push_back(std::move(before));
        const int undoLimit=std::clamp(std::atoi(GuiShared::field(*editor,"undoLimit","40").c_str()),1,256);
        if ((int)history.undo.size()>undoLimit) history.undo.erase(history.undo.begin());
        history.redo.clear();
        for (auto& mesh:terrain->meshes) mesh.destroy();
        terrain->meshes.clear();
        terrain->lightmap.destroy();
        terrain->lightmapNdotL.clear();
        terrain->lightmapSize=0;
        terrain->generateMesh();
        editor->fields["terrainEditorModified"]="1";
        const int processed=std::max(0,std::atoi(GuiShared::field(*editor,"terrainEditorProcessedActions").c_str()));
        editor->fields["terrainEditorProcessedActions"]=std::to_string(processed+1);
        return VMValue("");
    });
    auto applyTerrainEditorHistory=[getListCtrl](const auto& args,bool redo) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor) return VMValue("");
        auto& history=s_terrainEditorHistory[lowerName(editor->name)];
        auto& source=redo?history.redo:history.undo;
        auto& destination=redo?history.undo:history.redo;
        if (source.empty()) return VMValue("");
        if (!Engine::instance().hasGame()) return VMValue("");
        TerrainBlock* terrain=Engine::instance().game().world().terrain();
        if (!terrain||!terrain->loaded) return VMValue("");
        const TerrainEditorSnapshot& latest=source.back();
        if (terrain->size!=latest.size||latest.heights.size()!=(size_t)latest.size*latest.size)
            return VMValue("");
        destination.push_back({terrain->size,terrain->heights,terrain->emptySquares,
                               terrain->modifiedSquares,terrain->materialGroups,
                               terrain->splatPixels0,terrain->splatPixels1});
        TerrainEditorSnapshot snapshot=std::move(source.back());
        source.pop_back();
        terrain->heights=std::move(snapshot.heights);
        terrain->emptySquares=std::move(snapshot.emptySquares);
        terrain->modifiedSquares=std::move(snapshot.modifiedSquares);
        terrain->materialGroups=std::move(snapshot.materialGroups);
        terrain->splatPixels0=std::move(snapshot.splatPixels0);
        terrain->splatPixels1=std::move(snapshot.splatPixels1);
        if (terrain->splatPixels0.size()==(size_t)terrain->size*terrain->size*4)
            terrain->splatMap.loadRaw(terrain->splatPixels0.data(),terrain->size,terrain->size,4);
        else terrain->splatMap.destroy();
        if (terrain->splatPixels1.size()==(size_t)terrain->size*terrain->size*4)
            terrain->splatMap2.loadRaw(terrain->splatPixels1.data(),terrain->size,terrain->size,4);
        else terrain->splatMap2.destroy();
        for (auto& mesh:terrain->meshes) mesh.destroy();
        terrain->meshes.clear();
        terrain->lightmap.destroy();
        terrain->lightmapNdotL.clear();
        terrain->lightmapSize=0;
        terrain->generateMesh();
        editor->fields["terrainEditorModified"]="1";
        return VMValue("");
    };
    tsInstance->registerNative("TerrainEditor::undo", [applyTerrainEditorHistory](const auto& args) {
        return applyTerrainEditorHistory(args,false);
    });
    tsInstance->registerNative("TerrainEditor::redo", [applyTerrainEditorHistory](const auto& args) {
        return applyTerrainEditorHistory(args,true);
    });
    tsInstance->registerNative("TerrainEditor::mirrorTerrain", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||args.size()<2||GuiShared::field(*editor,"terrainEditorTerrain").empty()) return VMValue("");
        if (!Engine::instance().hasGame()) return VMValue("");
        TerrainBlock* terrain=Engine::instance().game().world().terrain();
        if (!terrain||!terrain->loaded) return VMValue("");
        TerrainEditorSnapshot before{terrain->size,terrain->heights,terrain->emptySquares,
                                    terrain->modifiedSquares,terrain->materialGroups,
                                    terrain->splatPixels0,terrain->splatPixels1};
        if (!TerrainRegisters::mirrorTerrainOctant(terrain->heights,terrain->emptySquares,
                terrain->splatPixels0,terrain->splatPixels1,terrain->size,args[1].toInt(),
                &terrain->modifiedSquares,&terrain->materialGroups)) return VMValue("");
        auto& history=s_terrainEditorHistory[lowerName(editor->name)];
        history.undo.push_back(std::move(before));
        const int limit=std::clamp(std::atoi(GuiShared::field(*editor,"undoLimit","40").c_str()),1,256);
        if ((int)history.undo.size()>limit) history.undo.erase(history.undo.begin());
        history.redo.clear();
        for (auto& mesh:terrain->meshes) mesh.destroy();
        terrain->meshes.clear();
        if (terrain->splatPixels0.size()==(size_t)terrain->size*terrain->size*4)
            terrain->splatMap.loadRaw(terrain->splatPixels0.data(),terrain->size,terrain->size,4);
        if (terrain->splatPixels1.size()==(size_t)terrain->size*terrain->size*4)
            terrain->splatMap2.loadRaw(terrain->splatPixels1.data(),terrain->size,terrain->size,4);
        terrain->lightmap.destroy();
        terrain->lightmapNdotL.clear();
        terrain->lightmapSize=0;
        terrain->generateMesh();
        editor->fields["terrainEditorModified"]="1";
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::resetSelWeights", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString())) {
                const bool reset=args[1].toBool();
                editor->fields["terrainEditorSelectionWeightsReset"]=reset?"1":"0";
                if (reset) {
                    editor->fields["terrainEditorSelectionWeightCount"]="0";
                    for (auto it=editor->fields.begin();it!=editor->fields.end();) {
                        if (it->first.rfind("terrainEditorSelectionWeight",0)==0&&
                            it->first!="terrainEditorSelectionWeightCount"&&
                            it->first!="terrainEditorSelectionWeightsReset") it=editor->fields.erase(it);
                        else ++it;
                    }
                }
            }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::clearSelection", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            editor->fields["terrainEditorSelectionCount"]="0";
            for (auto it=editor->fields.begin();it!=editor->fields.end();) {
                if (it->first.rfind("terrainEditorSelection",0)==0&&it->first!="terrainEditorSelectionCount")
                    it=editor->fields.erase(it);
                else ++it;
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::clearModifiedFlags", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            if (Engine::instance().hasGame()) if (TerrainBlock* terrain=Engine::instance().game().world().terrain())
                terrain->modifiedSquares.assign((size_t)terrain->size*terrain->size,0);
            editor->fields["terrainEditorModified"]="0";
            editor->fields["terrainEditorModifiedSquareCount"]="0";
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::getNumTextures", [getListCtrl](const auto& args) -> VMValue {
        auto* editor=getListCtrl(args.empty()?"":args[0].toString());
        if (!editor||GuiShared::field(*editor,"terrainEditorTerrain").empty()) return VMValue(0);
        if (!Engine::instance().hasGame()) return VMValue(0);
        const auto* terrain=Engine::instance().game().world().terrain();
        if (!terrain) return VMValue(0);
        return VMValue((int)std::count_if(terrain->textureNames.begin(),terrain->textureNames.end(),
            [](const std::string& name) { return !name.empty(); }));
    });
    tsInstance->registerNative("TerrainEditor::getTextureName", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* editor=getListCtrl(args[0].toString());
        if (!editor||GuiShared::field(*editor,"terrainEditorTerrain").empty()) return VMValue("");
        if (!Engine::instance().hasGame()) return VMValue("");
        const auto* terrain=Engine::instance().game().world().terrain();
        if (!terrain) return VMValue("");
        int index=args[1].toInt();
        for (const auto& name:terrain->textureNames) {
            if (name.empty()) continue;
            if (index--==0) return VMValue("terrain/"+name);
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::markEmptySquares", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            if (!Engine::instance().hasGame()) return VMValue("");
            auto* terrain=Engine::instance().game().world().terrain();
            int count=0;
            if (terrain&&terrain->loaded&&terrain->size>1&&
                terrain->heights.size()==(size_t)terrain->size*terrain->size) {
                const size_t squareCount=(size_t)terrain->size*terrain->size;
                terrain->emptySquares.assign(squareCount,0);
                auto& world=Engine::instance().game().world();
                std::vector<std::pair<const DTSShape*,MatrixF>> interiorFrames;
                for (const auto& interior:world.objects())
                    if (interior.shape&&interior.shape->isInterior&&!interior.shape->interiorBSP.empty())
                        interiorFrames.emplace_back(interior.shape,world.objectRenderModel(interior).inverse());
                for (int y=0;y<terrain->size;++y) for (int x=0;x<terrain->size;++x) {
                    const size_t index=(size_t)y*terrain->size+x;
                    bool insideInterior=false;
                    for (const auto& [shape,inverse]:interiorFrames) {
                        for (int corner=0;corner<4&&!insideInterior;++corner) {
                            const float gx=(float)x+(corner&1);
                            const float gy=(float)y+((corner>>1)&1);
                            const float wx=terrain->worldOffset.x+gx*terrain->squareSize;
                            const float wz=terrain->worldOffset.z-gy*terrain->squareSize;
                            const Point3F renderPoint{wx,terrain->sampleHeight(wx,wz),wz};
                            insideInterior=shape->interiorZoneForPoint(inverse.transform(renderPoint))>=0;
                        }
                        if (insideInterior) break;
                    }
                    if (insideInterior) {
                        terrain->emptySquares[index]=1;
                        ++count;
                    }
                }
                for (auto& mesh:terrain->meshes) mesh.destroy();
                terrain->meshes.clear();
                terrain->generateMesh();
            }
            editor->fields["terrainEditorEmptySquareCount"]=std::to_string(count);
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::buildMaterialMap", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            if (!Engine::instance().hasGame()) return VMValue("");
            auto* terrain=Engine::instance().game().world().terrain();
            if (!terrain||!terrain->buildMaterialMap()) return VMValue("");
            const int count=terrain?(int)std::count_if(terrain->textureNames.begin(),terrain->textureNames.end(),
                [](const std::string& name) { return !name.empty(); }):0;
            editor->fields["terrainEditorMaterialMapCount"]=std::to_string(count);
            editor->fields["terrainEditorMaterialMapBuilt"]="1";
            if (terrain&&!terrain->splatPixels0.empty()) {
                const size_t pixels=(size_t)terrain->size*terrain->size;
                for (int layer=0;layer<count;++layer) {
                    uint64_t total=0;
                    for (size_t i=0;i<pixels;++i) {
                        const auto& map=layer<4?terrain->splatPixels0:terrain->splatPixels1;
                        const size_t offset=i*4+(layer<4?layer:layer-4);
                        if (offset<map.size()) total+=map[offset];
                    }
                    const double coverage=pixels?static_cast<double>(total)/(255.0*pixels):0.0;
                    editor->fields["terrainEditorMaterialCoverage"+std::to_string(layer)]=std::to_string(coverage);
                }
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::setLoneBaseMaterial", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2)
            if (auto* editor=getListCtrl(args[0].toString()))
                editor->fields["terrainEditorLoneBaseMaterial"]=args[1].toString();
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::pushBaseMaterialInfo", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            const int index=std::max(0,std::atoi(GuiShared::field(*editor,"terrainEditorBaseMaterialStackCount").c_str()));
            editor->fields["terrainEditorBaseMaterialStack"+std::to_string(index)]=
                GuiShared::field(*editor,"terrainEditorLoneBaseMaterial");
            editor->fields["terrainEditorBaseMaterialStackCount"]=std::to_string(index+1);
        }
        return VMValue("");
    });
    tsInstance->registerNative("TerrainEditor::popBaseMaterialInfo", [getListCtrl](const auto& args) -> VMValue {
        if (auto* editor=getListCtrl(args.empty()?"":args[0].toString())) {
            const int count=std::max(0,std::atoi(GuiShared::field(*editor,"terrainEditorBaseMaterialStackCount").c_str()));
            if (count>0) {
                const std::string key="terrainEditorBaseMaterialStack"+std::to_string(count-1);
                editor->fields["terrainEditorLoneBaseMaterial"]=GuiShared::field(*editor,key.c_str());
                editor->fields.erase(key);
                editor->fields["terrainEditorBaseMaterialStackCount"]=std::to_string(count-1);
            } else Console::instance().printf(LogLevel::Warn,
                "TerrainEditor::popBaseMaterialInfo: material stack is empty");
        }
        return VMValue("");
    });
    auto terraformerKey=[](const std::vector<VMValue>& args) {
        if (args.empty()) return std::string("default");
        const std::string handle=args[0].toString();
        if (ScriptObject* object=ScriptEngine::instance().findObject(handle.c_str()))
            return lowerName(object->name.empty()?handle:object->name);
        return lowerName(handle);
    };
    tsInstance->registerNative("Terraformer::setTerrainInfo", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue("");
        const int blockSize=args[1].toInt(),tileSize=args[2].toInt();
        const float minHeight=args[3].toFloat(),heightRange=args[4].toFloat(),water=args[5].toFloat();
        s_terraformerStates[terraformerKey(args)].context.setInfo(
            blockSize,tileSize,minHeight,heightRange,water);
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::setShift", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()>=3) {
            auto& state=s_terraformerStates[terraformerKey(args)].context;
            state.shiftX=static_cast<float>(args[1].toInt());
            state.shiftY=static_cast<float>(args[2].toInt());
        }
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::setCameraPosition", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()>=3) {
            const float x=args[1].toFloat(),y=args[2].toFloat();
            const float z=args.size()>=4?args[3].toFloat():0.0f;
            if (std::isfinite(x)&&std::isfinite(y)&&std::isfinite(z)) {
                auto& state=s_terraformerStates[terraformerKey(args)].context;
                state.cameraX=x; state.cameraY=y; state.cameraZ=z;
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::getCameraPosition", [terraformerKey](const auto& args) -> VMValue {
        const auto& state=s_terraformerStates[terraformerKey(args)].context;
        char value[96];
        std::snprintf(value,sizeof(value),"%f %f %f",state.cameraX,state.cameraY,state.cameraZ);
        return VMValue(value);
    });
    tsInstance->registerNative("Terraformer::clearRegister", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()>=2) {
            s_terraformerStates[terraformerKey(args)].context.clear(args[1].toString());
        }
        return VMValue("");
    });
    auto parseTerrainArray=[](std::string text) {
        for (char& c:text) if (c==','||c=='['||c==']'||c=='('||c==')') c=' ';
        std::istringstream stream(text);
        std::vector<float> values;
        float value=0.0f;
        while (stream>>value) {
            if (!std::isfinite(value)||values.size()>=961) return std::vector<float>{};
            values.push_back(value);
        }
        return values;
    };
    tsInstance->registerNative("Terraformer::fBm", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue("");
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        context.fillFBm(args[1].toString(),(float)args[2].toInt(),args[3].toFloat(),
                        TerrainRegisters::octavesFromDetail(args[4].toString()),(uint32_t)args[5].toInt());
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::rigidMultiFractal", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue("");
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        context.fillRigid(args[1].toString(),(float)args[2].toInt(),args[3].toFloat(),
                          TerrainRegisters::octavesFromDetail(args[4].toString()),(uint32_t)args[5].toInt());
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::canyon", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        return VMValue(context.fillCanyon(args[1].toString(),args[2].toInt(),args[3].toFloat(),
                                          (uint32_t)args[4].toInt())?1:0);
    });
    tsInstance->registerNative("Terraformer::scale", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.scale(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toFloat())?1:0);
    });
    tsInstance->registerNative("Terraformer::blend", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue(0);
        const std::string op=lowerName(args[5].toString());
        int operation=0;
        if (op=="subtract") operation=1;
        else if (op=="max") operation=2;
        else if (op=="min") operation=3;
        else if (op=="multiply") operation=4;
        else if (op!="add") return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.blend(
            args[1].toString(),args[2].toString(),args[3].toString(),args[4].toFloat(),operation)?1:0);
    });
    tsInstance->registerNative("Terraformer::smooth", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.smooth(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toInt())?1:0);
    });
    tsInstance->registerNative("Terraformer::smoothRidges", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.smoothRidges(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toInt())?1:0);
    });
    tsInstance->registerNative("Terraformer::smoothWater", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.smoothWater(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toInt())?1:0);
    });
    tsInstance->registerNative("Terraformer::filter", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue(0);
        const auto kernel=parseTerrainArray(args[3].toString());
        return VMValue(s_terraformerStates[terraformerKey(args)].context.filter(
            args[1].toString(),args[2].toString(),kernel)?1:0);
    });
    tsInstance->registerNative("Terraformer::sinus", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue("");
        const auto params=parseTerrainArray(args[2].toString());
        s_terraformerStates[terraformerKey(args)].context.fillSinus(
            args[1].toString(),params,(uint32_t)args[3].toInt());
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::maskFBm", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<8) return VMValue("");
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        const std::string dst=args[1].toString();
        const auto filters=parseTerrainArray(args[5].toString());
        if (!context.fillFBm(dst,args[2].toInt(),args[3].toFloat(),3,(uint32_t)args[4].toInt()))
            return VMValue("");
        if (!context.scale(dst,dst,0.0f,1.0f)) return VMValue("");
        if (auto* out=context.find(dst))
            for (float& value:out->samples) value=TerrainRegisters::Context::sampleFilter(filters,value);
        if (args[6].toBool()) {
            const auto* distortion=context.find(args[7].toString());
            auto* out=context.find(dst);
            if (distortion&&out) for (size_t i=0;i<out->samples.size();++i)
                out->samples[i]*=distortion->samples[i];
        }
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::erodeThermal", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.erodeThermal(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toFloat(),args[5].toInt())?1:0);
    });
    tsInstance->registerNative("Terraformer::erodeHydraulic", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        const auto filters=parseTerrainArray(args[4].toString());
        return VMValue(s_terraformerStates[terraformerKey(args)].context.erodeHydraulic(
            args[1].toString(),args[2].toString(),args[3].toInt(),filters)?1:0);
    });
    tsInstance->registerNative("Terraformer::maskHeight", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue(0);
        const auto limits=parseTerrainArray(args[3].toString());
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        const bool result=context.maskHeight(args[1].toString(),args[2].toString(),limits);
        if (result&&args[4].toBool()) {
            const auto* distortion=context.find(args[5].toString());
            auto* out=context.find(args[2].toString());
            if (distortion&&out) for (size_t i=0;i<out->samples.size();++i)
                out->samples[i]*=distortion->samples[i];
        }
        return VMValue(result?1:0);
    });
    tsInstance->registerNative("Terraformer::maskSlope", [terraformerKey,parseTerrainArray](const auto& args) -> VMValue {
        if (args.size()<6) return VMValue(0);
        const auto limits=parseTerrainArray(args[3].toString());
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        const bool result=context.maskSlope(args[1].toString(),args[2].toString(),limits);
        if (result&&args[4].toBool()) {
            const auto* distortion=context.find(args[5].toString());
            auto* out=context.find(args[2].toString());
            if (distortion&&out) for (size_t i=0;i<out->samples.size();++i)
                out->samples[i]*=distortion->samples[i];
        }
        return VMValue(result?1:0);
    });
    tsInstance->registerNative("Terraformer::maskWater", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        const bool result=context.maskWater(args[1].toString(),args[2].toString());
        if (result&&args[3].toBool()) {
            const auto* distortion=context.find(args[4].toString());
            auto* out=context.find(args[2].toString());
            if (distortion&&out) for (size_t i=0;i<out->samples.size();++i)
                out->samples[i]*=distortion->samples[i];
        }
        return VMValue(result?1:0);
    });
    tsInstance->registerNative("Terraformer::mergeMasks", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        std::string sourceArray=args[1].toString();
        for (char& c:sourceArray) if (c==','||c=='['||c==']'||c=='('||c==')') c=' ';
        std::istringstream stream(sourceArray);
        std::vector<std::string> sources;
        for (std::string name;stream>>name;) sources.push_back(std::move(name));
        return VMValue(s_terraformerStates[terraformerKey(args)].context.mergeMasks(
            sources,args[2].toString())?1:0);
    });
    tsInstance->registerNative("Terraformer::turbulence", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<5) return VMValue(0);
        return VMValue(s_terraformerStates[terraformerKey(args)].context.turbulence(
            args[1].toString(),args[2].toString(),args[3].toFloat(),args[4].toFloat())?1:0);
    });
    tsInstance->registerNative("Terraformer::terrainData", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        TerrainBlock* terrain=Engine::instance().game().world().terrain();
        if (!terrain||!terrain->loaded||terrain->heights.empty()) return VMValue(0);
        if (context.width!=terrain->size||context.height!=terrain->size) {
            if (!context.setInfo(terrain->size,context.tileSize,context.minHeight,context.heightRange,context.waterPercent))
                return VMValue(0);
        }
        auto& grid=context.ensure(args[1].toString());
        for (size_t i=0;i<grid.samples.size();++i)
            grid.samples[i]=(terrain->heights[i]-context.minHeight)/context.heightRange;
        for (size_t layer=0;layer<context.materialSources.size();++layer) {
            auto& material=context.ensure(context.materialSources[layer]);
            for (size_t i=0;i<material.samples.size();++i) {
                const auto& pixels=layer<4?terrain->splatPixels0:terrain->splatPixels1;
                const size_t pixelOffset=i*4+(layer<4?layer:layer-4);
                material.samples[i]=pixelOffset<pixels.size()?pixels[pixelOffset]/255.0f:0.0f;
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("Terraformer::terrainFile", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        auto bytes=Engine::instance().fs().read(args[2].toString().c_str());
        if (bytes.empty()) return VMValue(0);
        TerrainBlock source;
        source.collisionOnly=true;
        if (!source.load(bytes.data(),bytes.size(),false)) return VMValue(0);
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        if (!context.setInfo(source.size,context.tileSize,context.minHeight,context.heightRange,context.waterPercent))
            return VMValue(0);
        auto& grid=context.ensure(args[1].toString());
        for (size_t i=0;i<grid.samples.size();++i)
            grid.samples[i]=(source.heights[i]-context.minHeight)/context.heightRange;
        return VMValue(1);
    });
    tsInstance->registerNative("Terraformer::setTerrain", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        const TerrainRegisters::Grid* grid=context.find(args[1].toString());
        TerrainBlock* terrain=Engine::instance().game().world().terrain();
        if (!grid||!terrain||grid->width!=terrain->size||grid->height!=terrain->size||
            terrain->heights.size()!=grid->samples.size()) return VMValue(0);
        for (size_t i=0;i<grid->samples.size();++i)
            terrain->heights[i]=context.minHeight+grid->samples[i]*context.heightRange;
        terrain->textureNames=context.materialNames;
        const size_t pixelCount=(size_t)terrain->size*terrain->size;
        terrain->splatPixels0.assign(pixelCount*4,0);
        terrain->splatPixels1.assign(pixelCount*4,0);
        std::vector<const TerrainRegisters::Grid*> materialGrids;
        for (const auto& name:context.materialSources) materialGrids.push_back(context.find(name));
        for (size_t i=0;i<pixelCount;++i) {
            uint32_t total=0;
            std::array<uint8_t,6> weights{};
            for (size_t layer=0;layer<materialGrids.size();++layer) {
                const float value=std::clamp(materialGrids[layer]->samples[i],0.0f,1.0f);
                weights[layer]=(uint8_t)std::lround(value*255.0f);
                total+=weights[layer];
            }
            if (!materialGrids.empty()&&total==0) weights[0]=255,total=255;
            if (materialGrids.empty()) terrain->splatPixels0[i*4]=255;
            for (size_t layer=0;layer<materialGrids.size();++layer) {
                const uint8_t value=total?static_cast<uint8_t>((uint32_t)weights[layer]*255u/total):0;
                if (layer<4) terrain->splatPixels0[i*4+layer]=value;
                else terrain->splatPixels1[i*4+layer-4]=value;
            }
        }
        terrain->loadMaterialTextures();
        terrain->splatMap.loadRaw(terrain->splatPixels0.data(),terrain->size,terrain->size,4);
        if (materialGrids.size()>4)
            terrain->splatMap2.loadRaw(terrain->splatPixels1.data(),terrain->size,terrain->size,4);
        for (auto& mesh:terrain->meshes) mesh.destroy();
        terrain->meshes.clear();
        terrain->lightmap.destroy();
        terrain->lightmapNdotL.clear();
        terrain->lightmapSize=0;
        terrain->generateMesh();
        return VMValue(1);
    });
    tsInstance->registerNative("TerrainBlock::save", [](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        auto& world=Engine::instance().game().world();
        TerrainBlock* terrain=world.terrain();
        if (!terrain) return VMValue(0);
        bool validReceiver=false;
        const int receiverId=args[0].toInt();
        if (ScriptObject* object=ScriptEngine::instance().findObject(args[0].toString().c_str()))
            validReceiver=EngineClasses::isA(object->className,"TerrainBlock");
        for (const auto& object:ScriptEngine::instance().missionObjects())
            if ((lowerName(object.name)==lowerName(args[0].toString())||object.id==receiverId)&&
                lowerName(object.className)=="terrainblock") { validReceiver=true; break; }
        if (!validReceiver&&lowerName(args[0].toString())!="terrain") return VMValue(0);
        return VMValue(terrain->saveToFile(args[1].toString())?1:0);
    });
    tsInstance->registerNative("Shockwave::setInitialState", [](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        Point3F position{},normal{};
        if (!parseVector(args[1],position)||!parseVector(args[2],normal)) return VMValue("");
        if (ScriptObject* object=ScriptEngine::instance().findObject(args[0].toString().c_str())) {
            auto format=[](const Point3F& p) {
                char value[96]; std::snprintf(value,sizeof(value),"%g %g %g",p.x,p.y,p.z); return std::string(value);
            };
            object->fields["pos"]=VMValue(format(position));
            object->fields["normal"]=VMValue(format(normal));
            object->fields["fade"]=VMValue(1.0f);
            object->fields["fog"]=VMValue(0.0f);
        }
        return VMValue("");
    });
    tsInstance->registerNative("Terraformer::setMaterials", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        auto parseNames=[](const std::string& text) {
            std::string normalized=text;
            for (char& c:normalized) if (c==','||c=='['||c==']'||c=='('||c==')') c=' ';
            std::istringstream stream(normalized);
            std::vector<std::string> names;
            for (std::string name;stream>>name;) names.push_back(std::move(name));
            return names;
        };
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        return VMValue(context.setMaterials(parseNames(args[1].toString()),parseNames(args[2].toString()))?1:0);
    });
    tsInstance->registerNative("Terraformer::loadGreyscale", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        const auto encoded=Engine::instance().fs().read(args[2].toString().c_str());
        if (encoded.empty()||encoded.size()>static_cast<size_t>(std::numeric_limits<int>::max())) return VMValue(0);
        int imageWidth=0,imageHeight=0,channels=0;
        unsigned char* image=stbi_load_from_memory(encoded.data(),(int)encoded.size(),&imageWidth,&imageHeight,&channels,1);
        if (!image||imageWidth<=0||imageHeight<=0) { if (image) stbi_image_free(image); return VMValue(0); }
        auto& context=s_terraformerStates[terraformerKey(args)].context;
        auto& grid=context.ensure(args[1].toString());
        for (int y=0;y<grid.height;++y) for (int x=0;x<grid.width;++x) {
            const int sx=std::min(imageWidth-1,(int)((int64_t)x*imageWidth/grid.width));
            const int sy=std::min(imageHeight-1,(int)((int64_t)y*imageHeight/grid.height));
            grid.at(x,y)=image[(size_t)sy*imageWidth+sx]/255.0f;
        }
        stbi_image_free(image);
        return VMValue(1);
    });
    tsInstance->registerNative("Terraformer::saveGreyscale", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        const auto& context=s_terraformerStates[terraformerKey(args)].context;
        const TerrainRegisters::Grid* grid=context.find(args[1].toString());
        if (!grid) return VMValue(0);
        std::vector<uint8_t> pixels(grid->samples.size());
        for (size_t i=0;i<pixels.size();++i)
            pixels[i]=(uint8_t)std::lround(std::clamp(grid->samples[i],0.0f,1.0f)*255.0f);
        std::string path;
        if (!TorchPath::safeOutputPath(".",args[2].toString().c_str(),path)) return VMValue(0);
        return VMValue(stbi_write_png(path.c_str(),grid->width,grid->height,1,
                                      pixels.data(),grid->width)?1:0);
    });
    tsInstance->registerNative("Terraformer::saveHeightField", [terraformerKey](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(0);
        const auto& context=s_terraformerStates[terraformerKey(args)].context;
        const TerrainRegisters::Grid* grid=context.find(args[1].toString());
        if (!grid||grid->width!=256||grid->height!=256) return VMValue(0);
        std::string path;
        if (!TorchPath::safeOutputPath(".",args[2].toString().c_str(),path)) return VMValue(0);
        std::ofstream file(path,std::ios::binary|std::ios::trunc);
        if (!file) return VMValue(0);
        const uint8_t version=0;
        file.write(reinterpret_cast<const char*>(&version),1);
        for (float sample:grid->samples) {
            const float height=std::clamp(context.minHeight+sample*context.heightRange,0.0f,2047.96875f);
            const uint16_t fixed=(uint16_t)std::lround(height*32.0f);
            const uint8_t bytes[2]={(uint8_t)(fixed&0xff),(uint8_t)(fixed>>8)};
            file.write(reinterpret_cast<const char*>(bytes),2);
        }
        std::vector<uint8_t> emptySquares(256u*256u,0);
        file.write(reinterpret_cast<const char*>(emptySquares.data()),(std::streamsize)emptySquares.size());
        for (int i=0;i<8;++i) {
            const std::string name=i<(int)context.materialNames.size()?context.materialNames[(size_t)i]:std::string();
            if (name.size()>255) return VMValue(0);
            const uint8_t length=(uint8_t)name.size();
            file.write(reinterpret_cast<const char*>(&length),1);
            if (length) file.write(name.data(),length);
        }
        for (const auto& source:context.materialSources) {
            const TerrainRegisters::Grid* material=context.find(source);
            if (!material||material->samples.size()!=grid->samples.size()) return VMValue(0);
            std::vector<uint8_t> alpha(material->samples.size());
            for (size_t i=0;i<alpha.size();++i)
                alpha[i]=(uint8_t)std::lround(std::clamp(material->samples[i],0.0f,1.0f)*255.0f);
            file.write(reinterpret_cast<const char*>(alpha.data()),(std::streamsize)alpha.size());
        }
        return VMValue(file.good()?1:0);
    });
    auto renderTerraformerPreview=[getListCtrl,terraformerKey](const auto& args,bool scaled) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* target=getListCtrl(args[1].toString());
        if (!target) return VMValue("");
        const auto& context=s_terraformerStates[terraformerKey(args)].context;
        const TerrainRegisters::Grid* grid=context.find(args[2].toString());
        if (!grid) return VMValue("");
        const auto [minimum,maximum]=std::minmax_element(grid->samples.begin(),grid->samples.end());
        const float range=*maximum-*minimum;
        std::vector<uint8_t> pixels(grid->samples.size()*4,255);
        for (size_t i=0;i<grid->samples.size();++i) {
            const float value=scaled&&range>1e-12f?(grid->samples[i]-*minimum)/range:grid->samples[i];
            const uint8_t grey=(uint8_t)std::lround(std::clamp(value,0.0f,1.0f)*255.0f);
            pixels[i*4]=pixels[i*4+1]=pixels[i*4+2]=grey;
        }
        target->terraformerPreview.destroy();
        target->terraformerPreview.loadRaw(pixels.data(),grid->width,grid->height,4);
        target->fields["terraformerPreviewSource"]=args[2].toString();
        target->fields["terraformerPreviewScaled"]=scaled?"1":"0";
        return VMValue("");
    };
    tsInstance->registerNative("Terraformer::preview", [renderTerraformerPreview](const auto& args) {
        return renderTerraformerPreview(args,false);
    });
    tsInstance->registerNative("Terraformer::previewScaled", [renderTerraformerPreview](const auto& args) {
        return renderTerraformerPreview(args,true);
    });
    auto fileObjectKey=[](const std::vector<VMValue>& args) {
        if (args.empty()) return std::string();
        const std::string handle=args[0].toString();
        if (ScriptObject* object=ScriptEngine::instance().findObject(handle.c_str()))
            return lowerName(object->name.empty()?std::to_string(object->id):object->name);
        return lowerName(handle);
    };
    auto openFileObject=[fileObjectKey](const auto& args,int mode) -> VMValue {
        if (args.size()<2||!TorchPath::isSafeLogicalPath(args[1].toString().c_str())) return VMValue(0);
        const std::string key=fileObjectKey(args);
        if (auto existing=s_fileObjectStates.find(key);existing!=s_fileObjectStates.end()) {
            if (existing->second.output.is_open()) existing->second.output.close();
            s_fileObjectStates.erase(existing);
        }
        std::string path;
        if (mode==0) {
            const std::string logical=args[1].toString();
            std::ifstream input(logical,std::ios::binary);
            if (input) {
                ScriptFileObjectState state;
                state.path=logical;
                state.contents.assign(std::istreambuf_iterator<char>(input),{});
                state.open=true;
                s_fileObjectStates[key]=std::move(state);
                return VMValue(1);
            }
            if (!Engine::instance().fs().fileExists(logical.c_str())) return VMValue(0);
            const auto bytes=Engine::instance().fs().read(logical.c_str());
            ScriptFileObjectState state;
            state.path=logical;
            state.contents.assign(bytes.begin(),bytes.end());
            state.open=true;
            s_fileObjectStates[key]=std::move(state);
            return VMValue(1);
        }
        if (!TorchPath::safeOutputPath(".",args[1].toString().c_str(),path)) return VMValue(0);
        ScriptFileObjectState state;
        state.path=path;
        state.output.open(path,std::ios::binary|(mode==1?std::ios::trunc:std::ios::app));
        if (!state.output) return VMValue(0);
        state.open=true;
        s_fileObjectStates[key]=std::move(state);
        return VMValue(1);
    };
    tsInstance->registerNative("FileObject::openForRead", [openFileObject](const auto& args) {
        return openFileObject(args,0);
    });
    tsInstance->registerNative("FileObject::openForWrite", [openFileObject](const auto& args) {
        return openFileObject(args,1);
    });
    tsInstance->registerNative("FileObject::openForAppend", [openFileObject](const auto& args) {
        return openFileObject(args,2);
    });
    tsInstance->registerNative("FileObject::isEOF", [fileObjectKey](const auto& args) -> VMValue {
        auto it=s_fileObjectStates.find(fileObjectKey(args));
        return VMValue(it==s_fileObjectStates.end()||!it->second.open||it->second.cursor>=it->second.contents.size()?1:0);
    });
    tsInstance->registerNative("FileObject::readLine", [fileObjectKey](const auto& args) -> VMValue {
        auto it=s_fileObjectStates.find(fileObjectKey(args));
        if (it==s_fileObjectStates.end()||!it->second.open||it->second.output.is_open()||
            it->second.cursor>=it->second.contents.size()) return VMValue("");
        const size_t begin=it->second.cursor;
        const size_t end=it->second.contents.find_first_of("\r\n",begin);
        if (end==std::string::npos) {
            it->second.cursor=it->second.contents.size();
            return VMValue(it->second.contents.substr(begin));
        }
        it->second.cursor=end+1;
        if (it->second.contents[end]=='\r'&&it->second.cursor<it->second.contents.size()&&
            it->second.contents[it->second.cursor]=='\n') ++it->second.cursor;
        return VMValue(it->second.contents.substr(begin,end-begin));
    });
    tsInstance->registerNative("FileObject::writeLine", [fileObjectKey](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto it=s_fileObjectStates.find(fileObjectKey(args));
        if (it!=s_fileObjectStates.end()&&it->second.open&&it->second.output.is_open()) {
            it->second.output<<args[1].toString()<<"\r\n";
            it->second.output.flush();
        }
        return VMValue("");
    });
    tsInstance->registerNative("FileObject::close", [fileObjectKey](const auto& args) -> VMValue {
        auto it=s_fileObjectStates.find(fileObjectKey(args));
        if (it!=s_fileObjectStates.end()) {
            if (it->second.output.is_open()) it->second.output.close();
            s_fileObjectStates.erase(it);
        }
        return VMValue("");
    });
    auto tcpObjectKey=[](const std::vector<VMValue>& args) {
        if (args.empty()) return std::string();
        const std::string handle=args[0].toString();
        if (ScriptObject* object=ScriptEngine::instance().findObject(handle.c_str()))
            return lowerName(object->name.empty()?std::to_string(object->id):object->name);
        return lowerName(handle);
    };
    auto dispatchTcpCallback=[this](const std::string& object,const std::string& method,
                                          const std::vector<VMValue>& callbackArgs=std::vector<VMValue>{}) {
        tsInstance->callObjectMethod(object,method,callbackArgs);
    };
    tsInstance->registerNative("TCPObject::connect", [tcpObjectKey,dispatchTcpCallback](const auto& args) {
        if (args.size()<2) return VMValue("");
        const std::string object=args[0].toString(),key=tcpObjectKey(args);
        std::string address=args[1].toString();
        const size_t scheme=address.find("://");
        if (scheme!=std::string::npos) address.erase(0,scheme+3);
        const size_t slash=address.find('/');
        if (slash!=std::string::npos) address.resize(slash);
        std::string host=address,service="80";
        if (const size_t colon=address.rfind(':');colon!=std::string::npos&&address.find(':')==colon) {
            host=address.substr(0,colon);
            service=address.substr(colon+1);
        }
        if (host.empty()||service.empty()) {
            dispatchTcpCallback(object,"onConnectFailed");
            return VMValue("");
        }
        auto old=s_tcpObjectStates.find(key);
        if (old!=s_tcpObjectStates.end()) {
            if (old->second.socket>=0) torch_close_socket(old->second.socket);
            if (old->second.listener>=0) torch_close_socket(old->second.listener);
            s_tcpObjectStates.erase(old);
        }
        ScriptTcpObjectState state;
        state.resolver=std::async(std::launch::async,[host,service]() {
            TcpResolveResult resolved;
            addrinfo hints{}; hints.ai_family=AF_UNSPEC; hints.ai_socktype=SOCK_STREAM;
            addrinfo* result=nullptr;
            resolved.error=torch_getaddrinfo(host.c_str(),service.c_str(),&hints,&result);
            for (addrinfo* entry=result;entry;entry=entry->ai_next) {
                if (entry->ai_addrlen>sizeof(sockaddr_storage)) continue;
                TcpResolvedAddress address;
                std::memcpy(&address.address,entry->ai_addr,entry->ai_addrlen);
                address.length=(socklen_t)entry->ai_addrlen;
                address.family=entry->ai_family; address.type=entry->ai_socktype; address.protocol=entry->ai_protocol;
                resolved.addresses.push_back(address);
            }
            if (result) freeaddrinfo(result);
            return resolved;
        });
        s_tcpObjectStates[key]=std::move(state);
        return VMValue("");
    });
    tsInstance->registerNative("TCPObject::listen", [tcpObjectKey,dispatchTcpCallback](const auto& args) {
        if (args.size()<2) return VMValue("");
        const std::string key=tcpObjectKey(args),object=args[0].toString();
        const int port=args[1].toInt();
        if (port<1||port>65535) return VMValue("");
        auto old=s_tcpObjectStates.find(key);
        if (old!=s_tcpObjectStates.end()) {
            if (old->second.socket>=0) torch_close_socket(old->second.socket);
            if (old->second.listener>=0) torch_close_socket(old->second.listener);
            s_tcpObjectStates.erase(old);
        }
        const int fd=torch_socket(AF_INET,SOCK_STREAM,0);
        if (fd<0) return VMValue("");
        int reuse=1; torch_setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));
        sockaddr_in address{}; address.sin_family=AF_INET; address.sin_addr.s_addr=htonl(INADDR_ANY);
        address.sin_port=htons((uint16_t)port);
        if (::bind(fd,(sockaddr*)&address,sizeof(address))<0||::listen(fd,8)<0) {
            torch_close_socket(fd); dispatchTcpCallback(object,"onListenFailed"); return VMValue("");
        }
        const int flags=torch_socket_fcntl(fd,F_GETFL,0);
        if (flags<0||torch_socket_fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0) { torch_close_socket(fd); return VMValue(""); }
        ScriptTcpObjectState state; state.listener=fd;
        s_tcpObjectStates[key]=std::move(state);
        return VMValue("");
    });
    tsInstance->registerNative("TCPObject::send", [tcpObjectKey,dispatchTcpCallback](const auto& args) {
        if (args.size()<2) return VMValue("");
        const std::string key=tcpObjectKey(args);
        auto it=s_tcpObjectStates.find(key);
        if (it==s_tcpObjectStates.end()||
            (it->second.socket<0&&!it->second.resolver.valid())||
            (it->second.socket>=0&&!it->second.connected&&!it->second.connecting)) return VMValue("");
        for (size_t i=1;i<args.size();++i) it->second.outgoing+=args[i].toString();
        if (it->second.connecting) return VMValue("");
        if (!flushNativeTcp(it->second)) {
            const std::string object=args[0].toString();
            torch_close_socket(it->second.socket);
            const bool listening=it->second.listener>=0;
            it->second.socket=-1; it->second.connected=false; it->second.outgoing.clear();
            if (!listening) s_tcpObjectStates.erase(it);
            dispatchTcpCallback(object,"onDisconnect");
        }
        return VMValue("");
    });
    tsInstance->registerNative("TCPObject::disconnect", [tcpObjectKey,dispatchTcpCallback](const auto& args) {
        if (args.empty()) return VMValue("");
        const std::string object=args[0].toString(),key=tcpObjectKey(args);
        auto it=s_tcpObjectStates.find(key);
        if (it!=s_tcpObjectStates.end()) {
            const bool wasConnected=it->second.connected;
            if (it->second.socket>=0) torch_close_socket(it->second.socket);
            if (it->second.listener>=0) torch_close_socket(it->second.listener);
            s_tcpObjectStates.erase(it);
            if (wasConnected) dispatchTcpCallback(object,"onDisconnect");
        }
        return VMValue("");
    });
    auto performHttp=[](const auto& args,bool post,bool secure=false) -> VMValue {
        const size_t needed=post?5:3;
        if (args.size()<needed) return VMValue("");
        const std::string object=args[0].toString(),address=args[1].toString();
        std::string url=address.find("://")==std::string::npos?"http://"+address:address;
        const std::string query=post?args[3].toString():(args.size()>3?args[3].toString():std::string());
        std::string body=post?args[4].toString():std::string();
        if (secure) {
            // SecureHTTPObject::onConnected: the request path is escaped as
            // HTTPObject's is; a GET's query carries the account id
            // ("?action=<id>\n<query>"), and a POST body starts with the id
            // and either "0" or, once setAuthenticated, "1 " and a token
            // encrypted with the login's session key.
            const won::LoginOutcome login=won::WonRuntime::instance().lastLogin();
            std::string path=args[2].toString();
            if (!post&&!query.empty()) path+="?action="+std::to_string(login.userId)+"\n"+query;
            else if (post&&!query.empty()) path+="?"+query;
            std::string escaped;
            static const char digits[]="0123456789ABCDEF";
            for (unsigned char c:path) {
                const bool escape=c<=0x20||c>=0x7F||c=='"'||c=='#'||c=='$'||c=='%'||c=='&'||c=='\''||
                                  c=='+'||c=='-'||c=='_'||c=='~';
                if (escape) { escaped+='%'; escaped+=digits[c>>4]; escaped+=digits[c&15]; }
                else escaped+=(char)c;
            }
            if (!escaped.empty()) {
                if (url.back()!='/'&&escaped.front()!='/') url+='/';
                url+=escaped;
            }
            if (post) {
                std::string prefix=std::to_string(login.userId)+"\r\n";
                ScriptObject* self=ScriptEngine::instance().findObject(object.c_str());
                const bool authenticated=self&&self->internals["__authenticated"].toInt()!=0;
                static won::Bytes counterKey;
                static uint32_t counter=0;
                if (login.sessionKey!=counterKey) { counterKey=login.sessionKey; counter=0; }
                if (authenticated&&login.sessionKey.size()>=4) {
                    const won::Bytes key(login.sessionKey.begin(),
                                         login.sessionKey.begin()+std::min<size_t>(8,login.sessionKey.size()));
                    prefix+="1 "+won::t2SecureHttpToken(key,++counter)+"\r\n";
                } else prefix+="0\r\n";
                body=prefix+body;
            }
        } else {
            if (!args[2].toString().empty()) {
                if (url.back()!='/'&&args[2].toString().front()!='/') url+='/';
                url+=args[2].toString();
            }
            if (!query.empty()) url+=(url.find('?')==std::string::npos?"?":"&")+query;
        }
        ScriptHttpRequestState state;
        state.object=object;
        state.response=std::async(std::launch::async,[url,body,post]() mutable {
        HttpRequestResult result;
        std::string pending;
        struct HttpBodyContext { HttpRequestResult* response; std::string* pending; } context{&result,&pending};
        auto writeBody=+[](char* data,size_t size,size_t count,void* user)->size_t {
            const size_t bytes=size*count;
            auto* context=static_cast<HttpBodyContext*>(user);
            context->response->gotBody=true;
            context->pending->append(data,bytes);
            size_t newline=0;
            while ((newline=context->pending->find('\n'))!=std::string::npos) {
                std::string line=context->pending->substr(0,newline);
                context->pending->erase(0,newline+1);
                if (!line.empty()&&line.back()=='\r') line.pop_back();
                context->response->lines.push_back(std::move(line));
            }
            return bytes;
        };
        auto discardHeaders=+[](char*,size_t size,size_t count,void*)->size_t {
            return size*count;
        };
        static const CURLcode curlInit=(curl_global_init(CURL_GLOBAL_DEFAULT),CURLE_OK);
        (void)curlInit;
        CURL* curl=curl_easy_init();
        if (!curl) return result;
        curl_easy_setopt(curl,CURLOPT_URL,url.c_str());
        curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
        curl_easy_setopt(curl,CURLOPT_CONNECTTIMEOUT_MS,3000L);
        curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,8000L);
        curl_easy_setopt(curl,CURLOPT_FOLLOWLOCATION,0L);
        curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,writeBody);
        curl_easy_setopt(curl,CURLOPT_WRITEDATA,&context);
        curl_easy_setopt(curl,CURLOPT_HEADERFUNCTION,discardHeaders);
        if (post) {
            curl_easy_setopt(curl,CURLOPT_POST,1L);
            curl_easy_setopt(curl,CURLOPT_POSTFIELDS,body.data());
            curl_easy_setopt(curl,CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)body.size());
        } else curl_easy_setopt(curl,CURLOPT_HTTPGET,1L);
        result.result=curl_easy_perform(curl);
        if (!pending.empty()) {
            if (pending.back()=='\r') pending.pop_back();
            result.lines.push_back(std::move(pending));
        }
        curl_easy_cleanup(curl);
        return result;
        });
        s_httpObjectRequests[lowerName(object)]=std::move(state);
        return VMValue("");
    };
    tsInstance->registerNative("HTTPObject::get", [performHttp](const auto& args) { return performHttp(args,false); });
    tsInstance->registerNative("HTTPObject::post", [performHttp](const auto& args) { return performHttp(args,true); });
    tsInstance->registerNative("SecureHTTPObject::get", [performHttp](const auto& args) { return performHttp(args,false,true); });
    tsInstance->registerNative("SecureHTTPObject::post", [performHttp](const auto& args) { return performHttp(args,true,true); });
    tsInstance->registerNative("Terraformer::generateSeed", [](const auto&) -> VMValue {
        return VMValue((int32_t)Nav::RandomLCG::generateSeed());
    });
    tsInstance->registerNative("GuiPopUpMenuCtrl::forceClose", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                ctl->menuOpen = false;
                ctl->hoveredItem = -1;
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiPopUpMenuCtrl::forceOnAction", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->menuOpen = true;
            ctl->hoveredItem = -1;
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFilterCtrl::identity", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        const int count = std::clamp(std::atoi(GuiShared::field(*ctl, "controlPoints", "7").c_str()), 0, 256);
        ctl->filterCurve.resize((size_t)count);
        for (int i = 0; i < count; ++i)
            ctl->filterCurve[i] = count > 1 ? (float)i / (float)(count - 1) : 0.0f;
        return VMValue("");
    });
    tsInstance->registerNative("GuiFilterCtrl::setValue", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2 || args.size() > 19) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl) {
            ctl->filterCurve.clear();
            if (args.size() == 2) {
                std::istringstream values(args[1].toString());
                std::string value;
                while (values >> value) ctl->filterCurve.push_back((float)std::strtod(value.c_str(), nullptr));
            } else {
                for (size_t i = 1; i < args.size() && i <= 18; ++i)
                    ctl->filterCurve.push_back((float)args[i].toDouble());
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFilterCtrl::getValue", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue("");
        std::string value;
        char buffer[32];
        for (float point : ctl->filterCurve) {
            std::snprintf(buffer, sizeof(buffer), "%1.5f ", (double)point);
            value += buffer;
        }
        return VMValue(value);
    });
    auto dtsViewSequences = [getListCtrl](const auto& args) {
        std::vector<std::string> sequences;
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return sequences;
        std::string shapeName = ctl->modelShape;
        if (shapeName.empty()) {
            for (const char* field : {"shapeFile", "shape", "modelShape", "model"}) {
                shapeName = GuiShared::field(*ctl, field);
                if (!shapeName.empty()) break;
            }
        }
        if (shapeName.empty()) return sequences;

        std::vector<std::string> paths;
        paths.push_back(shapeName);
        if (shapeName.find('/') == std::string::npos)
            paths.push_back("shapes/" + shapeName);
        const size_t pathCount = paths.size();
        for (size_t i = 0; i < pathCount; ++i) {
            const std::string path = paths[i];
            if (path.size() < 4 || strcasecmp(path.c_str() + path.size() - 4, ".dts") != 0)
                paths.push_back(path + ".dts");
        }
        for (const auto& path : paths) {
            const auto data = Engine::instance().fs().read(path.c_str());
            if (data.empty()) continue;
            DTSShape shape;
            shape.name = path;
            if (!shape.load(data.data(), data.size()) || !shape.loaded) continue;
            sequences.reserve(shape.animations.size());
            for (const auto& animation : shape.animations) sequences.push_back(animation.name);
            return sequences;
        }
        return sequences;
    };
    tsInstance->registerNative("GuiDTSView::getAnimationSequences", [dtsViewSequences](const auto& args) -> VMValue {
        const auto sequences = dtsViewSequences(args);
        std::string value;
        for (const auto& sequence : sequences) {
            if (!value.empty()) value += '\t';
            value += sequence;
        }
        return VMValue(value);
    });
    tsInstance->registerNative("GuiDTSView::setSkin", [getListCtrl](const auto& args) -> VMValue {
        if (auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString()))
            ctl->modelSkin = args.size() > 1 ? args[1].toString() : std::string();
        return VMValue("");
    });
    tsInstance->registerNative("GuiDTSView::loop", [getListCtrl](const auto& args) -> VMValue {
        if (auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString()))
            ctl->modelLoop = args.size() > 1 && args[1].toBool();
        return VMValue("");
    });
    tsInstance->registerNative("GuiDTSView::animate", [getListCtrl](const auto& args) -> VMValue {
        if (auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString()))
            ctl->modelAnimate = args.size() > 1 && args[1].toBool();
        return VMValue("");
    });
    tsInstance->registerNative("GuiDTSView::getSeqCount", [dtsViewSequences](const auto& args) -> VMValue {
        return VMValue(std::to_string(dtsViewSequences(args).size()));
    });
    auto updateListContentHeight=[](GuiControl* ctl) {
        if (!ctl) return;
        const float configuredHeight=(float)std::atof(GuiShared::field(*ctl,"rowHeight").c_str());
        auto* font=Engine::instance().hasRenderer()?Engine::instance().renderer().getFont():nullptr;
        const float rowHeight=configuredHeight>0.0f?configuredHeight:(font?font->charHeight+2.0f:14.0f);
        ctl->contentH=(float)ctl->listRows.size()*rowHeight;
        auto textWidth=[font](const std::string& text) {
            return font?font->measure(text.c_str()).x:(float)text.size()*8.0f;
        };
        float contentWidth=0.0f;
        if (!ctl->listColumns.empty()) {
            for (const auto& column:ctl->listColumns)
                contentWidth+=std::max(0.0f,column.width);
        } else {
            for (const auto& row:ctl->listRows) {
                const size_t tab=row.find('\t');
                const std::string first=row.substr(0,tab);
                float width=textWidth(first)+8.0f;
                if (tab!=std::string::npos)
                    width=std::max(width,136.0f+textWidth(row.substr(tab+1))+8.0f);
                contentWidth=std::max(contentWidth,width);
            }
        }
        ctl->contentW=contentWidth;
    };
    auto scrollToControlTop=[](GuiControl* ctl) {
        if (!ctl) return;
        GuiControl* scroll=ctl->parent;
        while (scroll&&scroll->className!="GuiScrollCtrl") scroll=scroll->parent;
        if (scroll) scroll->scrollY=std::max(0.0f,scroll->contentH-scroll->extentY);
        else ctl->scrollY=0.0f;
    };
    tsInstance->registerNative("GuiEmailBrowser::addRow", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 6) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl) {
            const int id = args[1].toInt();
            const size_t row = ctl->listRows.size();
            ctl->listRowIds.push_back(id);
            ctl->listRows.push_back(args[2].toString() + "\t" + args[3].toString() + "\t" + args[4].toString());
            ctl->fields["emailFlags" + std::to_string(row)] = args[5].toString();
            updateListContentHeight(ctl);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::clear", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString())) {
            ctl->listRows.clear();
            ctl->listRowIds.clear();
            ctl->selectedRow = -1;
            updateListContentHeight(ctl);
            for (auto it = ctl->fields.begin(); it != ctl->fields.end();) {
                if (it->first.rfind("emailFlags", 0) == 0) it = ctl->fields.erase(it);
                else ++it;
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::findById", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl)
            for (size_t i = 0; i < ctl->listRowIds.size(); ++i)
                if (ctl->listRowIds[i] == args[1].toInt()) return VMValue((int)i);
        return VMValue(-1);
    });
    tsInstance->registerNative("GuiEmailBrowser::getSelectedId", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || ctl->selectedRow < 0 || ctl->selectedRow >= (int)ctl->listRowIds.size()) return VMValue(-1);
        return VMValue(ctl->listRowIds[ctl->selectedRow]);
    });
    tsInstance->registerNative("GuiEmailBrowser::removeRowByIndex", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int index = args[1].toInt();
        if (ctl && index >= 0 && index < (int)ctl->listRows.size()) {
            ctl->listRows.erase(ctl->listRows.begin() + index);
            if (index < (int)ctl->listRowIds.size()) ctl->listRowIds.erase(ctl->listRowIds.begin() + index);
            if (ctl->selectedRow == index) ctl->selectedRow = -1;
            else if (ctl->selectedRow > index) --ctl->selectedRow;
            for (int row = index; row < (int)ctl->listRows.size(); ++row) {
                auto value = ctl->fields.find("emailFlags" + std::to_string(row + 1));
                if (value == ctl->fields.end()) ctl->fields.erase("emailFlags" + std::to_string(row));
                else ctl->fields["emailFlags" + std::to_string(row)] = value->second;
            }
            ctl->fields.erase("emailFlags" + std::to_string(ctl->listRows.size()));
            updateListContentHeight(ctl);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::removeRowById", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i) {
            if (ctl->listRowIds[i] != args[1].toInt()) continue;
            ctl->listRows.erase(ctl->listRows.begin() + i);
            ctl->listRowIds.erase(ctl->listRowIds.begin() + i);
            if (ctl->selectedRow == (int)i) ctl->selectedRow = -1;
            else if (ctl->selectedRow > (int)i) --ctl->selectedRow;
            for (int row = (int)i; row < (int)ctl->listRows.size(); ++row) {
                auto value = ctl->fields.find("emailFlags" + std::to_string(row + 1));
                if (value == ctl->fields.end()) ctl->fields.erase("emailFlags" + std::to_string(row));
                else ctl->fields["emailFlags" + std::to_string(row)] = value->second;
            }
            ctl->fields.erase("emailFlags" + std::to_string(ctl->listRows.size()));
            updateListContentHeight(ctl);
            break;
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::selectRowById", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl)
            for (size_t i = 0; i < ctl->listRowIds.size(); ++i)
                if (ctl->listRowIds[i] == args[1].toInt()) { ctl->selectedRow = (int)i; break; }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::setRow", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 6) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl)
            for (size_t i = 0; i < ctl->listRowIds.size(); ++i)
                if (ctl->listRowIds[i] == args[1].toInt()) {
                    ctl->listRows[i] = args[2].toString() + "\t" + args[3].toString() + "\t" + args[4].toString();
                    ctl->fields["emailFlags" + std::to_string(i)] = args[5].toString();
                    updateListContentHeight(ctl);
                    break;
                }
        return VMValue("");
    });
    tsInstance->registerNative("GuiEmailBrowser::setRowFlags", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl)
            for (size_t i = 0; i < ctl->listRowIds.size(); ++i)
                if (ctl->listRowIds[i] == args[1].toInt()) {
                    ctl->fields["emailFlags" + std::to_string(i)] = args[2].toString();
                    break;
                }
        return VMValue("");
    });
    tsInstance->registerNative("DebugView::addLine", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue("");
        Point3F start{}, end{}, color{};
        if (!parseVector(args[1], start) || !parseVector(args[2], end) || !parseVector(args[3], color))
            return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString()))
            ctl->debugLines.push_back(args[1].toString() + "\t" + args[2].toString() + "\t" + args[3].toString());
        return VMValue("");
    });
    tsInstance->registerNative("DebugView::clearLines", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty())
            if (auto* ctl = getListCtrl(args[0].toString())) ctl->debugLines.clear();
        return VMValue("");
    });
    tsInstance->registerNative("DebugView::setText", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int line = args[1].toInt();
        if (!ctl || line < 0 || line >= (int)ctl->debugTextLines.size()) return VMValue("");
        ctl->debugTextLines[line] = args[2].toString().substr(0, 255);
        ctl->debugTextColors[line].clear();
        if (args.size() >= 4) {
            float r, g, b;
            const std::string color = args[3].toString();
            if (std::sscanf(color.c_str(), "%f %f %f", &r, &g, &b) == 3)
                ctl->debugTextColors[line] = color;
        }
        return VMValue("");
    });
    tsInstance->registerNative("DebugView::clearText", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        if (args.size() < 2 || args[1].toInt() < 0) {
            ctl->debugTextLines.fill("");
            ctl->debugTextColors.fill("");
        } else {
            const int line = args[1].toInt();
            if (line < (int)ctl->debugTextLines.size()) {
                ctl->debugTextLines[line].clear();
                ctl->debugTextColors[line].clear();
            }
        }
        return VMValue("");
    });
    auto hudChatAddLine = [getListCtrl,ts=tsInstance](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* control=getListCtrl(args[0].toString());
        if (!control) return VMValue("");
        ScriptObject* vector=ScriptEngine::instance().findObject("HudMessageVector");
        if (!vector||!EngineClasses::isA(vector->className,"MessageVector")) {
            control->hudLines.push_back(args[1].toString());
            return VMValue("");
        }
        const std::string text=args[1].toString();
        GuiControl* pageDown=getListCtrl("chatPageDown");
        const bool adjustPosition=pageDown&&pageDown->visible;
        const int maxLines=std::max(0,ts->getGlobal("$pref::HudMessageLogSize").toInt());
        int count=std::max(0,vector->internals["__lineCount"].toInt());
        while (!adjustPosition&&count>0&&count>=maxLines) {
            const int tag=vector->internals["__lineTag0"].toInt();
            if (tag!=0) {
                if (ScriptObject* tagged=ScriptEngine::instance().findObject(std::to_string(tag).c_str()))
                    ScriptEngine::instance().deleteScriptObject(tagged->name);
            }
            for (int i=1;i<count;++i) {
                vector->internals["__line"+std::to_string(i-1)]=vector->internals["__line"+std::to_string(i)];
                vector->internals["__lineTag"+std::to_string(i-1)]=vector->internals["__lineTag"+std::to_string(i)];
            }
            vector->internals.erase("__line"+std::to_string(count-1));
            vector->internals.erase("__lineTag"+std::to_string(count-1));
            --count;
        }
        const VMValue lastTarget=ts->getGlobal("$LastHudTarget");
        vector->internals["__line"+std::to_string(count)]=text;
        vector->internals["__lineTag"+std::to_string(count)]=lastTarget;
        vector->internals["__lineCount"]=VMValue(count+1);
        ts->setGlobal("$LastHudTarget",VMValue(0));
        if (pageDown) {
            pageDown->visible=adjustPosition;
            if (adjustPosition) {
                if (GuiControl* outer=getListCtrl("outerChatHud")) pageDown->posX=outer->extentX-20.0f;
                const int length=std::clamp(ts->getGlobal("$pref::chatHudLength").toInt(),1,3);
                const float scrollHeight=ts->getGlobal("$chatScrollLenY["+std::to_string(length)+"]").toFloat();
                if (scrollHeight>0.0f) pageDown->posY=scrollHeight-6.0f;
            }
        }
        control->hudLines.clear();
        for (int i=0;i<count+1;++i)
            control->hudLines.push_back(vector->internals["__line"+std::to_string(i)].toString());
        return VMValue("");
    };
    auto hudCommandAddLine = [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        if (auto* control=getListCtrl(args[0].toString())) {
            constexpr size_t maxCommandLines=30;
            if (control->hudLines.size()>=maxCommandLines) control->hudLines.erase(control->hudLines.begin());
            control->hudLines.push_back(args[1].toString());
        }
        return VMValue("");
    };
    tsInstance->registerNative("HudChat::addLine", hudChatAddLine);
    tsInstance->registerNative("HudCommandMsg::addLine", hudCommandAddLine);
    // HudNavDisplay marker types by name (case-insensitive), -1 otherwise.
    auto navMarkerType = [](const std::string& name) -> int {
        static const std::pair<const char*, int> types[] = {
            {"ClientWaypoint", GuiControl::NavClientWaypoint}, {"MissionWaypoint", GuiControl::NavMissionWaypoint},
            {"PotentialTask", GuiControl::NavPotentialTask}, {"AssignedTask", GuiControl::NavAssignedTask},
            {"Target", GuiControl::NavTarget}};
        for (const auto& [typeName, type] : types)
            if (strcasecmp(name.c_str(), typeName) == 0) return type;
        return -1;
    };
    tsInstance->registerNative("HudNavDisplay::setMarkerTypeVisible",
                               [getListCtrl, navMarkerType](const auto& args) -> VMValue {
        auto* ctl = args.size() >= 3 ? getListCtrl(args[0].toString()) : nullptr;
        const int type = args.size() >= 3 ? navMarkerType(args[1].toString()) : -1;
        if (ctl && type != -1) ctl->navMarkerVisible[type] = args[2].toBool();
        return VMValue("");
    });
    tsInstance->registerNative("HudNavDisplay::isMarkerTypeVisible",
                               [getListCtrl, navMarkerType](const auto& args) -> VMValue {
        auto* ctl = args.size() >= 2 ? getListCtrl(args[0].toString()) : nullptr;
        const int type = args.size() >= 2 ? navMarkerType(args[1].toString()) : -1;
        return VMValue(ctl && type != -1 && ctl->navMarkerVisible[type] ? 1 : 0);
    });
    // Only a potential task is kept; anything else clears the kept target.
    tsInstance->registerNative("HudNavDisplay::keepClientTargetAlive", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.size() >= 2 ? getListCtrl(args[0].toString()) : nullptr;
        if (!ctl) return VMValue("");
        ScriptObject* object = ScriptEngine::instance().findObject(args[1].toString().c_str());
        auto* target = object ? dynamic_cast<ClientTargetObject*>(object->engine.get()) : nullptr;
        ctl->navKeptTarget = target && target->type == ClientTargetObject::PotentialTask
            ? std::to_string(ScriptEngine::instance().objectId(object)) : std::string();
        return VMValue("");
    });
    // GuiVoteCtrl: the setters clamp to [0, 1]; the getters print "%f".
    {
        using VoteField = float GuiControl::VoteValues::*;
        const std::pair<const char*, VoteField> voteFields[] = {
            {"Quorum", &GuiControl::VoteValues::quorum}, {"Pass", &GuiControl::VoteValues::pass},
            {"Yes", &GuiControl::VoteValues::yes}, {"No", &GuiControl::VoteValues::no}};
        for (const auto& [suffix, field] : voteFields) {
            const VoteField member = field;
            tsInstance->registerNative(std::string("GuiVoteCtrl::set") + suffix + "Value",
                                       [getListCtrl, member](const auto& args) -> VMValue {
                auto* ctl = args.size() >= 2 ? getListCtrl(args[0].toString()) : nullptr;
                if (ctl) ctl->vote.*member = std::clamp((float)std::atof(args[1].toString().c_str()), 0.0f, 1.0f);
                return VMValue("");
            });
            tsInstance->registerNative(std::string("GuiVoteCtrl::get") + suffix + "Value",
                                       [getListCtrl, member](const auto& args) -> VMValue {
                auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
                char buffer[64];
                std::snprintf(buffer, sizeof buffer, "%f", ctl ? (double)(ctl->vote.*member) : 0.0);
                return VMValue(std::string(buffer));
            });
        }
    }
    tsInstance->registerNative("clear", [getListCtrl](const auto& args) -> VMValue {
        std::string cname = args.empty() ? "" : args[0].toString();
        auto* ctl = getListCtrl(cname);
        if (ctl) {
            ctl->listRows.clear();
            ctl->listRowIds.clear();
            ctl->selectedRow = -1;
            ctl->contentH = 0.0f;
            ctl->contentW = 0.0f;
            ctl->hoveredItem = -1;
            ctl->menuItems.clear();
            for (auto it=ctl->fields.begin();it!=ctl->fields.end();) {
                if (it->first.rfind("rowColor",0)==0||it->first.rfind("rowStyle",0)==0||
                    it->first.rfind("rowActive",0)==0||it->first.rfind("emailFlags",0)==0)
                    it=ctl->fields.erase(it);
                else ++it;
            }
            if (ctl->className == "ShellTabGroupCtrl" || ctl->className == "GuiTabBookCtrl") {
                ctl->tabs.clear();
                ctl->selectedTab = -1;
            }
            if (ctl->className == "GuiTreeView" || ctl->className == "GuiTreeViewCtrl") {
                ctl->treeItems.clear();
                ctl->freeTreeItemIds.clear();
                ctl->selectedTreeItem = 0;
                ctl->nextTreeItemId = 1;
            }
            if (ctl->className.find("PopUpMenu") != std::string::npos) {
                ctl->text.clear();
                ctl->menuOpen = false;
                ctl->hoveredItem = -1;
            }
            for (auto it=ctl->fields.begin();it!=ctl->fields.end();) {
                if (it->first.rfind("rowColor",0)==0||it->first.rfind("rowStyle",0)==0||
                    it->first.rfind("rowActive",0)==0) it=ctl->fields.erase(it);
                else ++it;
            }
            if (ctl->className == "GuiTreeView") {
                ctl->treeItems.clear();
                ctl->selectedTreeItem = 0;
                ctl->nextTreeItemId = 1;
            }
        } else if (auto* obj = ScriptEngine::instance().findObject(cname.c_str());
                   obj && obj->className == "MessageVector") {
            obj->internals.clear();
            obj->internals["__lineCount"] = VMValue(0);
            return VMValue("");
        }
        return VMValue(1);
    });
    tsInstance->registerNative("add", [getListCtrl](const auto& args) -> VMValue {
        // GuiPopUpMenuCtrl::add(text, id) overrides SimSet::add, so a menu
        // entry whose text is a number ("32" bpp) is never an object id.
        auto* target = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
        const bool menuAdd = target && args.size() >= 3 &&
            (EngineClasses::isA(target->className, "GuiPopUpMenuCtrl") ||
             EngineClasses::isA(target->className, "ShellLaunchMenu"));
        if (args.size() >= 2 && !menuAdd) {
            auto* group = ScriptEngine::instance().findObject(args[0].toString().c_str());
            auto* childObject = ScriptEngine::instance().findObject(args[1].toString().c_str());
            if (group && childObject && ScriptEngine::instance().isSimSet(group)) {
                // A declared (nested) parent link gives way to real membership.
                childObject->internals.erase("parent");
                ScriptEngine::instance().addToSet(group, childObject);
                // A GuiControl is its own SimGroup: a control added to one
                // (objectiveHud.add(new GuiTextCtrl() {...})) is its child.
                if (Engine::instance().hasGuiRenderer() &&
                    EngineClasses::isA(group->className, "GuiControl") &&
                    EngineClasses::isA(childObject->className, "GuiControl")) {
                    GuiControl* parentCtl = getListCtrl(args[0].toString());
                    GuiControl* childCtl = getListCtrl(args[1].toString());
                    if (parentCtl && childCtl && childCtl != parentCtl && childCtl->parent != parentCtl) {
                        if (childCtl->parent) {
                            auto& siblings = childCtl->parent->children;
                            siblings.erase(std::remove(siblings.begin(), siblings.end(), childCtl), siblings.end());
                        }
                        parentCtl->addChild(childCtl);
                    }
                }
                return VMValue(1);
            }
        }
        if (args.size() >= 2 && !menuAdd) {
            auto* parent = getListCtrl(args[0].toString());
            auto* child = getListCtrl(args[1].toString());
            if (parent && child && child != parent) parent->addChild(child);
            if (args.size() == 2) return VMValue(1);
        }
        if (args.size() < 3) return VMValue(1);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(1);
        // Blank display names (interpreter string-lifetime bug during
        // first-pass cascades) render as unselectable blank rows — skip.
        bool popupMenu = ctl->className.find("PopUpMenu") != std::string::npos;
        if (popupMenu && args[1].toString().empty()) return VMValue(1);
        // ShellLaunchMenu uses add(id, text), popup menus use add(text, id)
        std::string txt;
        int id;
        if (ctl->className == "ShellLaunchMenu") {
            id = (int)args[1].toDouble();
            txt = args[2].toString();
        } else {
            txt = args[1].toString();
            id = (int)args[2].toDouble();
        }
        const int scheme=args.size()>=4?args[3].toInt():0;
        ctl->menuItems.push_back({id, txt, false,scheme});
        return VMValue(1);
    });
    tsInstance->registerNative("remove", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(1);
        auto* group = ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (group && ScriptEngine::instance().isSimSet(group)) {
            auto* child = ScriptEngine::instance().findObject(args[1].toString().c_str());
            return VMValue(ScriptEngine::instance().removeFromSet(group, child) ? 1 : 0);
        }
        auto* parent = getListCtrl(args[0].toString());
        auto* child = getListCtrl(args[1].toString());
        if (!parent || !child) return VMValue(1);
        auto it = std::find(parent->children.begin(), parent->children.end(), child);
        if (it != parent->children.end()) {
            parent->children.erase(it);
            child->parent = nullptr;
        }
        return VMValue(1);
    });
    tsInstance->registerNative("addSeparator", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(1);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(1);
        ctl->menuItems.push_back({0, "", true});
        return VMValue(1);
    });

    auto getOrCreateCtrl = [](const std::string& name) -> GuiControl* {
        auto& g = Engine::instance().guiRenderer();
        auto* ctl = g.findControl(name);
        if (!ctl && ScriptEngine::instance().findObject(name.c_str())) {
            ctl = g.soToGui(name, nullptr);
        }
        return ctl;
    };

    tsInstance->registerNative("addLaunchTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        // args[0] = %this (object name), args[1] = text, args[2] = gui, args[3] = makeInactive
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getOrCreateCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        std::string txt = args[1].toString();
        std::string gui = args[2].toString();
        bool makeInactive = args.size() > 3 && args[3].toDouble() != 0;
        int id = (int)ctl->tabs.size();
        ctl->tabs.push_back({txt, !makeInactive});
        auto* sobj = ctl->scriptObject();
        if (sobj) {
            std::string gk = "gui[" + std::to_string(id) + "]";
            sobj->fields[gk] = VMValue(gui);
            std::string kk = "key[" + std::to_string(id) + "]";
            sobj->fields[kk] = VMValue("0");
        }
        return VMValue(1);
    });

    tsInstance->registerNative("viewLastTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || ctl->tabs.empty()) return VMValue(0);
        int idx = (int)ctl->tabs.size() - 1;
        ctl->selectedTab = idx;
        auto& gr = Engine::instance().guiRenderer();
        for (int i = 0; i < (int)ctl->tabs.size(); ++i) {
            if (ctl->tabs[i].active) {
                ctl->selectedTab = i;
                auto* sobj = ctl->scriptObject();
                if (sobj) {
                    std::string gk = "gui[" + std::to_string(i) + "]";
                    auto gi = sobj->fields.find(gk);
                    if (gi != sobj->fields.end() && !gi->second.toString().empty()) {
                        gr.setContent(gi->second.toString());
                        return VMValue(1);
                    }
                }
            }
        }
        return VMValue(1);
    });

    tsInstance->registerNative("closeCurrentTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || ctl->selectedTab < 0 || ctl->selectedTab >= (int)ctl->tabs.size()) return VMValue(0);
        ctl->tabs.erase(ctl->tabs.begin() + ctl->selectedTab);
        if (ctl->selectedTab >= (int)ctl->tabs.size())
            ctl->selectedTab = (int)ctl->tabs.size() - 1;
        return VMValue(1);
    });

    tsInstance->registerNative("closeTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getOrCreateCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        std::string gui = args[1].toString();
        std::string key = args[2].toString();
        int idx = -1;
        auto* sobj = ctl->scriptObject();
        if (sobj) {
            for (int i = 0; i < (int)ctl->tabs.size(); ++i) {
                std::string gk = "gui[" + std::to_string(i) + "]";
                std::string kk = "key[" + std::to_string(i) + "]";
                auto gi = sobj->fields.find(gk);
                auto ki = sobj->fields.find(kk);
                if (gi != sobj->fields.end() && ki != sobj->fields.end() &&
                    gi->second.toString() == gui && ki->second.toString() == key) {
                    idx = i;
                    break;
                }
            }
        }
        if (idx < 0 || idx >= (int)ctl->tabs.size()) return VMValue(0);
        ctl->tabs.erase(ctl->tabs.begin() + idx);
        if (ctl->selectedTab >= (int)ctl->tabs.size())
            ctl->selectedTab = (int)ctl->tabs.size() - 1;
        return VMValue(1);
    });

    tsInstance->registerNative("removeTabByIndex", [getOrCreateCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getOrCreateCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        int idx = (int)args[1].toDouble();
        if (idx < 0 || idx >= (int)ctl->tabs.size()) return VMValue(0);
        ctl->tabs.erase(ctl->tabs.begin() + idx);
        if (ctl->selectedTab >= (int)ctl->tabs.size())
            ctl->selectedTab = (int)ctl->tabs.size() - 1;
        if (auto* ts = Engine::instance().script().ts()) {
            if (ts->hasFunction(ctl->name + "::onSelect") && ctl->selectedTab >= 0)
                ts->callFunction(ctl->name + "::onSelect", {VMValue(ctl->name), VMValue(ctl->tabs[ctl->selectedTab].id), VMValue(ctl->tabs[ctl->selectedTab].text)});
        }
        return VMValue(1);
    });

    tsInstance->registerNative("addTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        std::string cname = args.empty() ? "" : args[0].toString();
        auto* ctl = getOrCreateCtrl(cname);
        if (ctl && args.size() >= 3) {
            int id = (int)args[1].toDouble();
            if (id < 0 || id > 65535) return VMValue(1); // reject invalid/absurd tab ids
            std::string txt = args[2].toString();
            const int insertion = args.size() >= 5
                ? std::clamp(args[4].toInt(), 0, (int)ctl->tabs.size())
                : (int)ctl->tabs.size();
            if (ctl->selectedTab >= insertion) ++ctl->selectedTab;
            ctl->tabs.insert(ctl->tabs.begin() + insertion, {txt, true, id});
            // Optional set argument: GM_TabView.addTab(3, "WARRIOR SETUP", 1)
            // puts that tab in an alternate skin set
            if (args.size() >= 4)
                ctl->tabs[insertion].set = (int)args[3].toDouble();
            // Store gui[i]/key[i] by the tab's display index, not its script id.
            if (ScriptObject* sobj = ScriptEngine::instance().findObject(args[0].toString().c_str())) {
                if (insertion < (int)ctl->tabs.size() - 1) {
                    for (int i = (int)ctl->tabs.size() - 1; i > insertion; --i) {
                        for (const char* prefix : {"gui[", "key["}) {
                            const std::string from = std::string(prefix) + std::to_string(i - 1) + "]";
                            const std::string to = std::string(prefix) + std::to_string(i) + "]";
                            auto value = sobj->fields.find(from);
                            if (value == sobj->fields.end()) sobj->fields.erase(to);
                            else {
                                sobj->fields[to] = value->second;
                                sobj->fields.erase(from);
                            }
                        }
                    }
                }
                std::string gk = "gui[" + std::to_string(insertion) + "]";
                const bool appended = insertion == (int)ctl->tabs.size() - 1;
                if (!appended || sobj->fields.find(gk) == sobj->fields.end()) {
                    sobj->fields[gk] = VMValue(txt);
                    sobj->fields["key[" + std::to_string(insertion) + "]"] = VMValue("0");
                }
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("tabCount", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        return VMValue((int)(ctl ? ctl->tabs.size() : 0));
    });
    // ShellTabGroupCtrl tab sets: addSet(id, bitmapBase, ...) registers an
    // alternate skin; getTabSet(tabId) reports which set a tab belongs to
    // (GameGui.cs: GM_TabView.addSet(1,"gui/shll_horztabbuttonB",...) /
    // GM_TabFrame.setAltColor(%this.getTabSet(%id) != 0))
    tsInstance->registerNative("addSet", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 3)
            ctl->tabSets[(int)args[1].toDouble()] = args[2].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("getTabSet", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(0);
        int id = (int)args[1].toDouble();
        for (const auto& tab : ctl->tabs)
            if (tab.id == id) return VMValue(tab.set);
        return VMValue(0);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::clearTabSets", [getOrCreateCtrl](const auto& args) -> VMValue {
        if (auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString())) ctl->tabSets.clear();
        return VMValue("");
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getSelectedText", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || ctl->selectedTab < 0 || ctl->selectedTab >= (int)ctl->tabs.size()) return VMValue("");
        return VMValue(ctl->tabs[ctl->selectedTab].text);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getSelectedId", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || ctl->selectedTab < 0 || ctl->selectedTab >= (int)ctl->tabs.size()) return VMValue(-1);
        return VMValue(ctl->tabs[ctl->selectedTab].id);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getTabId", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int index = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl || index < 0 || index >= (int)ctl->tabs.size()) return VMValue(-1);
        return VMValue(ctl->tabs[index].id);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getTabIndex", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int id = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl) return VMValue(-1);
        for (size_t i = 0; i < ctl->tabs.size(); ++i)
            if (ctl->tabs[i].id == id) return VMValue((int)i);
        return VMValue(-1);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getTabSetByIndex", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int index = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl || index < 0 || index >= (int)ctl->tabs.size()) return VMValue(-1);
        return VMValue(ctl->tabs[index].set);
    });
    tsInstance->registerNative("ShellTabGroupCtrl::getTabText", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int id = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl) return VMValue("");
        for (const auto& tab : ctl->tabs)
            if (tab.id == id) return VMValue(tab.text);
        return VMValue("");
    });
    tsInstance->registerNative("ShellTabGroupCtrl::setTabText", [getOrCreateCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto* ctl = getOrCreateCtrl(args[0].toString());
        const int id = args[1].toInt();
        if (ctl)
            for (auto& tab : ctl->tabs)
                if (tab.id == id) { tab.text = args[2].toString(); break; }
        return VMValue("");
    });
    tsInstance->registerNative("ShellTabGroupCtrl::removeTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int id = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl) return VMValue("");
        auto it = std::find_if(ctl->tabs.begin(), ctl->tabs.end(), [id](const auto& tab) { return tab.id == id; });
        if (it != ctl->tabs.end()) {
            const int index = (int)std::distance(ctl->tabs.begin(), it);
            ctl->tabs.erase(it);
            if (ctl->selectedTab == index) ctl->selectedTab = -1;
            else if (ctl->selectedTab > index) --ctl->selectedTab;
        }
        return VMValue("");
    });
    tsInstance->registerNative("ShellTabGroupCtrl::removeSet", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        const int set = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl) return VMValue("");
        int selectedIndex = -1;
        if (ctl->selectedTab >= 0 && ctl->selectedTab < (int)ctl->tabs.size()) {
            if (ctl->tabs[ctl->selectedTab].set != set) {
                selectedIndex = ctl->selectedTab;
                for (int i = 0; i < ctl->selectedTab; ++i)
                    if (ctl->tabs[i].set == set) --selectedIndex;
            }
        }
        ctl->tabs.erase(std::remove_if(ctl->tabs.begin(), ctl->tabs.end(),
                                      [set](const auto& tab) { return tab.set == set; }), ctl->tabs.end());
        ctl->selectedTab = selectedIndex;
        return VMValue("");
    });
    tsInstance->registerNative("getSelectedTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl ? ctl->selectedTab : -1);
    });
    tsInstance->registerNative("setSelectedByIndex", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) {
            int idx = (int)args[1].toDouble();
            ctl->selectedTab = idx;
            if (idx >= 0 && idx < (int)ctl->tabs.size()) {
                auto* ts = Engine::instance().script().ts();
                bool has = ts && ts->hasFunction(ctl->name + "::onSelect");
                if (ts && has)
                    ts->callFunction(ctl->name + "::onSelect", {VMValue(ctl->name), VMValue(ctl->tabs[idx].id), VMValue(ctl->tabs[idx].text)});
            }
        }
        return VMValue(1);
    });
    // Popup menus select by item id; tab groups select by tab id. The distinct
    // setSelectedByIndex native handles index-based tab selection.
    tsInstance->registerNative("setSelected", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) {
            int idx = (int)args[1].toDouble();
            // Popup menu: stock setSelected is ID-based (ids survive sort)
            if (!ctl->menuItems.empty()) {
                int row = -1;
                for (int i = 0; i < (int)ctl->menuItems.size(); i++)
                    if (ctl->menuItems[i].id == idx) { row = i; break; }
                if (row == -1 && idx >= 0 && idx < (int)ctl->menuItems.size() && ctl->menuItems[idx].id == idx)
                    row = idx; // sequential ids: positional == id
                if (row != -1) {
                    ctl->selectedRow = row;
                    ctl->text = ctl->menuItems[row].text;
                } else {
                    ctl->selectedRow = -1;
                    ctl->text.clear();
                }
            } else if (ctl->className == "GuiPopUpMenuCtrl") {
                ctl->selectedRow = -1;
                ctl->text.clear();
            }
            if (ctl->className == "ShellTabGroupCtrl" || ctl->className == "GuiTabBookCtrl") {
                for (int tabIndex = 0; tabIndex < (int)ctl->tabs.size(); ++tabIndex) {
                    if (ctl->tabs[tabIndex].id != idx) continue;
                    ctl->selectedTab = tabIndex;
                    auto* ts = Engine::instance().script().ts();
                    if (ts && ts->hasFunction(ctl->name + "::onSelect"))
                        ts->callFunction(ctl->name + "::onSelect",
                            {VMValue(ctl->name), VMValue(ctl->tabs[tabIndex].id), VMValue(ctl->tabs[tabIndex].text)});
                    return VMValue(1);
                }
                return VMValue(0);
            }
            if (idx >= 0 && idx < (int)ctl->tabs.size()) {
                ctl->selectedTab = idx;
                auto* ts = Engine::instance().script().ts();
                bool has = ts && ts->hasFunction(ctl->name + "::onSelect");
                if (ts && has)
                    ts->callFunction(ctl->name + "::onSelect", {VMValue(ctl->name), VMValue(ctl->tabs[idx].id), VMValue(ctl->tabs[idx].text)});
                return VMValue(1);
            }
            // Popup menu: stock T2's ShellPopupMenu::setSelected only
            // updates the display — it does NOT fire name::onSelect.
            // Script callbacks fire solely from real user clicks (the
            // renderer's hit-test path).  Firing here re-triggered
            // ::onSelect cascades during GUI wake (e.g. RaceGender
            // setSelected inside WarriorPopup::onSelect), which re-filled
            // lists and wrote the first-scanned skin over the player's
            // saved preference on every startup.
        }
        return VMValue(1);
    });

    // viewTab: args[0]=%this, args[1]=text, args[2]=gui, args[3]=key
    tsInstance->registerNative("viewTab", [getOrCreateCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getOrCreateCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        std::string text = args[1].toString();
        std::string guiArg = args.size() > 2 ? args[2].toString() : "";
        std::string keyArg = args.size() > 3 ? args[3].toString() : "";
        int foundIdx = -1;
        if (!text.empty()) {
            for (int i = 0; i < (int)ctl->tabs.size(); ++i) {
                if (ctl->tabs[i].text == text) { foundIdx = i; break; }
            }
        }
        if (foundIdx < 0 && !guiArg.empty()) {
            auto* sobj = ctl->scriptObject();
            if (sobj) {
                for (int i = 0; i < (int)ctl->tabs.size(); ++i) {
                    std::string gk = "gui[" + std::to_string(i) + "]";
                    std::string kk = "key[" + std::to_string(i) + "]";
                    auto gi = sobj->fields.find(gk);
                    auto ki = sobj->fields.find(kk);
                    if (gi != sobj->fields.end() && ki != sobj->fields.end() &&
                        gi->second.toString() == guiArg && ki->second.toString() == keyArg) {
                        foundIdx = i;
                        break;
                    }
                }
            }
        }
        if (foundIdx < 0 || foundIdx >= (int)ctl->tabs.size()) return VMValue(0);
        ctl->selectedTab = foundIdx;
        auto* ts = Engine::instance().script().ts();
        if (ts && ts->hasFunction(ctl->name + "::onSelect"))
            ts->callFunction(ctl->name + "::onSelect", {VMValue(ctl->name), VMValue(foundIdx), VMValue(ctl->tabs[foundIdx].text)});
        return VMValue(1);
    });


    // viewLastTab and closeCurrentTab have script implementations; let them run.
    tsInstance->registerNative("isTabActive", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) {
            int idx = (int)args[1].toDouble();
            if (idx >= 0 && idx < (int)ctl->tabs.size()) return VMValue(ctl->tabs[idx].active ? 1 : 0);
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setTabActive", [getOrCreateCtrl](const auto& args) -> VMValue {
        auto* ctl = getOrCreateCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 3) {
            const int id = (int)args[1].toDouble();
            bool act = args[2].toBool();
            for (auto& tab : ctl->tabs)
                if (tab.id == id) { tab.active = act; break; }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("getSelected", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(0);
        // Popups report the selected entry's ID (ids survive sorting)
        if (ctl->className == "GuiPopUpMenuCtrl") {
            if (ctl->selectedRow >= 0 && ctl->selectedRow < (int)ctl->menuItems.size())
                return VMValue(ctl->menuItems[ctl->selectedRow].id);
            return VMValue(0);
        }
        if (!ctl->menuItems.empty()) {
            if (ctl->selectedRow >= 0 && ctl->selectedRow < (int)ctl->menuItems.size()) {
                return VMValue(ctl->menuItems[ctl->selectedRow].id);
            }
            return VMValue(-1);
        }
        return VMValue(ctl->selectedRow);
    });
    tsInstance->registerNative("getSelectedId", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(0);
        if (EngineClasses::isA(ctl->className, "GuiTextListCtrl") && ctl->selectedRow < 0)
            return VMValue(-1);
        // For text lists, return the logical id of the selected row (the id
        // passed to addRow, e.g. the global mission id) rather than the row
        // index — stock T2 lookups (e.g. $HostMissionFile[<id>]) use this id.
        if (ctl->selectedRow >= 0 && ctl->selectedRow < (int)ctl->listRowIds.size())
            return VMValue(ctl->listRowIds[ctl->selectedRow]);
        return VMValue(ctl->selectedRow < 0 ? 0 : ctl->selectedRow);
    });
    // GuiTextListCtrl::setSelectedCell: selecting a row runs the list's
    // script onSelect(%id, %text), as a click does.
    auto selectListRow = [](GuiControl* ctl, int row) {
        ctl->selectedRow = row;
        if (row < 0 || row >= (int)ctl->listRows.size() || row >= (int)ctl->listRowIds.size()) return;
        auto* ts = ScriptEngine::instance().ts();
        const std::string& key = ctl->scriptKey.empty() ? ctl->name : ctl->scriptKey;
        if (ts && !key.empty())
            ts->callObjectMethod(key, "onSelect",
                                 {VMValue(ctl->listRowIds[row]), VMValue(ctl->listRows[row])});
    };
    tsInstance->registerNative("setSelectedById", [getListCtrl, selectListRow](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(0);
        int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); i++) {
            if (ctl->listRowIds[i] == id) { selectListRow(ctl, (int)i); return VMValue(1); }
        }
        selectListRow(ctl, -1);
        return VMValue(0);
    });
    tsInstance->registerNative("getValue", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl) {
            if (ctl->className == "GuiRadioCtrl" || ctl->className == "ShellRadioButton" || ctl->className == "GuiCheckBoxCtrl")
                return VMValue((double)(ctl->checked ? 1 : 0));
            if (ctl->selectedRow >= 0 && ctl->selectedRow < (int)ctl->listRows.size())
                return VMValue(ctl->listRows[ctl->selectedRow]);
            return VMValue(ctl->text);
        }
        return VMValue(std::string(""));
    });
    tsInstance->registerNative("setSelectedRow", [getListCtrl, selectListRow](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) selectListRow(ctl, args[1].toInt());
        return VMValue(1);
    });
    tsInstance->registerNative("getRowTextById", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(std::string(""));
        int id = args[1].toInt();
        // Search menuItems first (popup menus), then listRows (text lists)
        for (auto& item : ctl->menuItems)
            if (item.id == id) return VMValue(item.text);
        for (size_t i = 0; i < ctl->listRowIds.size(); i++)
            if (ctl->listRowIds[i] == id) return VMValue(ctl->listRows[i]);
        return VMValue(std::string(""));
    });
    // getRowText(index) — return text of row at index
    tsInstance->registerNative("getRowText", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(std::string(""));
        int row = args[1].toInt();
        if (row >= 0 && row < (int)ctl->listRows.size())
            return VMValue(ctl->listRows[row]);
        return VMValue(std::string(""));
    });
    // rowCount() — return total number of rows
    tsInstance->registerNative("rowCount", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(0);
        if (!ctl->menuItems.empty()) return VMValue((int32_t)ctl->menuItems.size());
        return VMValue((int32_t)ctl->listRows.size());
    });
    tsInstance->registerNative("getRowCount", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return ctl ? VMValue((int32_t)ctl->listRows.size()) : VMValue(0);
    });
    // getText() — return the currently selected/displayed text
    tsInstance->registerNative("getText", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(std::string(""));
        return VMValue(ctl->text);
    });
    // getTextById(id) — return text of item with matching id
    tsInstance->registerNative("getTextById", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(std::string(""));
        int id = args[1].toInt();
        for (auto& item : ctl->menuItems)
            if (item.id == id) return VMValue(item.text);
        for (size_t i = 0; i < ctl->listRowIds.size(); i++)
            if (ctl->listRowIds[i] == id) return VMValue(ctl->listRows[i]);
        return VMValue(std::string(""));
    });
    tsInstance->registerNative("size", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(0);
        // Check menuItems first (popup menus), then listRows (text lists)
        if (!ctl->menuItems.empty()) return VMValue((int32_t)ctl->menuItems.size());
        return VMValue((int32_t)ctl->listRows.size());
    });
    tsInstance->registerNative("findText", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(0);
        std::string search = args[1].toString();
        // Search menuItems first (popup menus), then listRows (text lists)
        for (int i = 0; i < (int)ctl->menuItems.size(); i++)
            if (ctl->menuItems[i].text == search) return VMValue(ctl->menuItems[i].id);
        for (int i = 0; i < (int)ctl->listRows.size(); i++)
            if (ctl->listRows[i] == search) return VMValue(i);
        return VMValue(-1);
    });
    tsInstance->registerNative("GuiTextListCtrl::findTextIndex", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(-1);
        const std::string search = args[1].toString();
        auto equalsNoCase = [](const std::string& a, const std::string& b) {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
        };
        for (size_t i = 0; i < ctl->listRows.size(); ++i)
            if (equalsNoCase(ctl->listRows[i], search)) return VMValue((int)i);
        return VMValue(-1);
    });
    tsInstance->registerNative("ShellFancyTextList::findTextIndex", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(-1);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(-1);
        const std::string search = args[1].toString();
        for (size_t i = 0; i < ctl->listRows.size(); ++i)
            if (ctl->listRows[i] == search) return VMValue((int)i);
        return VMValue(-1);
    });
    tsInstance->registerNative("GuiTextListCtrl::sortNumerical", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        const int column = std::max(0, args[1].toInt());
        const bool increasing = args.size() < 3 || args[2].toBool();
        const int selectedRow=ctl->selectedRow;
        auto columnText = [column](const std::string& row) {
            size_t start = 0;
            for (int i = 0; i < column; ++i) {
                start = row.find('\t', start);
                if (start == std::string::npos) return std::string();
                ++start;
            }
            const size_t end = row.find('\t', start);
            return row.substr(start, end == std::string::npos ? end : end - start);
        };
        std::vector<size_t> order(ctl->listRows.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            const std::string lhs = columnText(ctl->listRows[a]);
            const std::string rhs = columnText(ctl->listRows[b]);
            char* lhsEnd = nullptr;
            char* rhsEnd = nullptr;
            const long lhsParsed = std::strtol(lhs.c_str(), &lhsEnd, 10);
            const long rhsParsed = std::strtol(rhs.c_str(), &rhsEnd, 10);
            const long lhsNumber = lhsEnd == lhs.c_str() ? 0 : lhsParsed;
            const long rhsNumber = rhsEnd == rhs.c_str() ? 0 : rhsParsed;
            if (lhsNumber != rhsNumber)
                return increasing ? lhsNumber < rhsNumber : lhsNumber > rhsNumber;
            std::string left = ctl->listRows[a], right = ctl->listRows[b];
            std::transform(left.begin(), left.end(), left.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            std::transform(right.begin(), right.end(), right.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            return left<right;
        });
        std::vector<std::string> rows;
        std::vector<int> ids;
        std::map<std::string,std::string> styles;
        rows.reserve(order.size());
        ids.reserve(order.size());
        for (size_t row=0;row<order.size();++row) {
            const size_t i=order[row];
            rows.push_back(ctl->listRows[i]);
            ids.push_back(i < ctl->listRowIds.size() ? ctl->listRowIds[i] : 0);
            for (const char* prefix:{"rowColor","rowStyle","rowActive"}) {
                auto it=ctl->fields.find(std::string(prefix)+std::to_string(i));
                if (it!=ctl->fields.end()) styles[std::string(prefix)+std::to_string(row)]=it->second;
            }
        }
        ctl->listRows = std::move(rows);
        ctl->listRowIds = std::move(ids);
        for (auto it=ctl->fields.begin();it!=ctl->fields.end();) {
            if (it->first.rfind("rowColor",0)==0||it->first.rfind("rowStyle",0)==0||it->first.rfind("rowActive",0)==0)
                it=ctl->fields.erase(it);
            else ++it;
        }
        ctl->fields.insert(styles.begin(),styles.end());
        ctl->selectedRow=selectedRow>=0&&selectedRow<(int)ctl->listRows.size()?selectedRow:-1;
        return VMValue("");
    });
    tsInstance->registerNative("GuiTextListCtrl::scrollVisible", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int row = args[1].toInt();
        if (!ctl || row < 0 || row >= (int)ctl->listRows.size()) return VMValue("");
        float rowHeight = 14.0f;
        if (Engine::instance().hasRenderer()) {
            if (auto* font = Engine::instance().renderer().getFont()) rowHeight = (float)font->charHeight + 2.0f;
        }
        const std::string configuredHeight = GuiShared::field(*ctl, "rowHeight");
        if (!configuredHeight.empty() && std::atof(configuredHeight.c_str()) > 0.0)
            rowHeight = (float)std::atof(configuredHeight.c_str());
        GuiControl* scroll = ctl->parent;
        while (scroll && scroll->className != "GuiScrollCtrl") scroll = scroll->parent;
        if (scroll) {
            const float top = row * rowHeight;
            if (top < scroll->scrollY) scroll->scrollY = top;
            else if (top + rowHeight > scroll->scrollY + scroll->extentY)
                scroll->scrollY = top + rowHeight - scroll->extentY;
            const float maxScroll = std::max(0.0f, (float)ctl->listRows.size() * rowHeight - scroll->extentY);
            scroll->scrollY = std::clamp(scroll->scrollY, 0.0f, maxScroll);
        }
        return VMValue("");
    });
    auto frameOffsets = [](GuiControl* ctl, const char* key) {
        std::vector<int> offsets;
        if (!ctl) return offsets;
        std::istringstream input(GuiShared::field(*ctl, key));
        int value;
        while (input >> value) offsets.push_back(value);
        return offsets;
    };
    auto storeFrameOffsets = [](GuiControl* ctl, const char* key, const std::vector<int>& offsets) {
        if (!ctl) return;
        std::ostringstream output;
        for (size_t i = 0; i < offsets.size(); ++i) {
            if (i) output << ' ';
            output << offsets[i];
        }
        const std::string value = output.str();
        ctl->fields[key] = value;
        if (auto* object = ctl->scriptObject()) object->fields[key] = VMValue(value);
    };
    auto balanceFrameOffsets = [frameOffsets,storeFrameOffsets](GuiControl* ctl,const char* key,bool horizontal) {
        if (!ctl) return;
        auto offsets=frameOffsets(ctl,key);
        if (offsets.empty()) return;
        const int extent=(int)(horizontal?ctl->extentX:ctl->extentY);
        const int border=std::max(0,std::atoi(GuiShared::field(*ctl,"borderWidth","4").c_str()));
        const int available=std::max(0,extent-(int)(offsets.size()-1)*border);
        const auto otherOffsets=frameOffsets(ctl,horizontal?"rows":"columns");
        const int otherCount=std::max(1,(int)otherOffsets.size());
        std::vector<int> minimums(offsets.size(),0);
        for (size_t frame=0;frame<offsets.size();++frame) {
            for (int other=0;other<otherCount;++other) {
                const int cell=horizontal?other*(int)offsets.size()+(int)frame
                                         :(int)frame*otherCount+other;
                int width=0,height=0;
                const std::string extentText=GuiShared::field(*ctl,
                    ("frameMinExtent"+std::to_string(cell)).c_str());
                if (!extentText.empty()&&std::sscanf(extentText.c_str(),"%d %d",&width,&height)==2) {
                    minimums[frame]=std::max(minimums[frame],std::max(0,horizontal?width:height));
                } else if (cell>=0&&cell<(int)ctl->children.size()&&ctl->children[(size_t)cell]) {
                    const GuiControl* child=ctl->children[(size_t)cell];
                    minimums[frame]=std::max(minimums[frame],std::max(0,(int)std::ceil(
                        horizontal?child->minExtentX:child->minExtentY)));
                }
            }
        }
        const int totalMinimum=std::accumulate(minimums.begin(),minimums.end(),0);
        if (totalMinimum>0&&totalMinimum<=available) {
            const int extra=available-totalMinimum;
            const int each=extra/(int)offsets.size(),remainder=extra%(int)offsets.size();
            int position=0;
            for (size_t frame=0;frame<offsets.size();++frame) {
                offsets[frame]=position;
                position+=minimums[frame]+each+(frame<(size_t)remainder?1:0)+border;
            }
        } else {
            const float frameSize=(float)(extent-(int)(offsets.size()-1)*border)/(float)offsets.size();
            for (size_t i=0;i<offsets.size();++i)
                offsets[i]=(int)((float)i*(frameSize+(float)border));
        }
        storeFrameOffsets(ctl,key,offsets);
        GuiRenderer::layoutFrameSet(ctl);
    };
    tsInstance->registerNative("GuiFrameSetCtrl::getColumnCount", [getListCtrl, frameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue((int)frameOffsets(ctl, "columns").size());
    });
    tsInstance->registerNative("GuiFrameSetCtrl::getRowCount", [getListCtrl, frameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue((int)frameOffsets(ctl, "rows").size());
    });
    tsInstance->registerNative("GuiFrameSetCtrl::getColumnOffset", [getListCtrl, frameOffsets](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const auto offsets = frameOffsets(getListCtrl(args[0].toString()), "columns");
        const int index = args[1].toInt();
        if (index < 0 || index >= (int)offsets.size()) {
            Console::instance().printf(LogLevel::Error,"GuiFrameSetCtrl::getColumnOffset: invalid index [%d]",index);
            return VMValue(0);
        }
        return VMValue(offsets[index]);
    });
    tsInstance->registerNative("GuiFrameSetCtrl::getRowOffset", [getListCtrl, frameOffsets](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const auto offsets = frameOffsets(getListCtrl(args[0].toString()), "rows");
        const int index = args[1].toInt();
        if (index < 0 || index >= (int)offsets.size()) {
            Console::instance().printf(LogLevel::Error,"GuiFrameSetCtrl::getRowOffset: invalid index [%d]",index);
            return VMValue(0);
        }
        return VMValue(offsets[index]);
    });
    tsInstance->registerNative("GuiFrameSetCtrl::addColumn", [getListCtrl, frameOffsets, storeFrameOffsets, balanceFrameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl) {
            auto offsets = frameOffsets(ctl, "columns");
            offsets.push_back(0);
            storeFrameOffsets(ctl, "columns", offsets);
            balanceFrameOffsets(ctl,"columns",true);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::addRow", [getListCtrl, frameOffsets, storeFrameOffsets, balanceFrameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl) {
            auto offsets = frameOffsets(ctl, "rows");
            offsets.push_back(0);
            storeFrameOffsets(ctl, "rows", offsets);
            balanceFrameOffsets(ctl,"rows",false);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::setColumnOffset", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl) GuiRenderer::setFrameSetColumnOffset(ctl, args[1].toInt(), args[2].toInt());
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::setRowOffset", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl) GuiRenderer::setFrameSetRowOffset(ctl, args[1].toInt(), args[2].toInt());
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::removeColumn", [getListCtrl, frameOffsets, storeFrameOffsets, balanceFrameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        auto offsets = frameOffsets(ctl, "columns");
        if (offsets.empty()) {
            Console::instance().printf(LogLevel::Error,"GuiFrameSetCtrl::removeColumn: no columns to remove");
            return VMValue("");
        }
        offsets.pop_back();
        storeFrameOffsets(ctl, "columns", offsets);
        balanceFrameOffsets(ctl,"columns",true);
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::removeRow", [getListCtrl, frameOffsets, storeFrameOffsets, balanceFrameOffsets](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        auto offsets = frameOffsets(ctl, "rows");
        if (offsets.empty()) {
            Console::instance().printf(LogLevel::Error,"GuiFrameSetCtrl::removeRow: no rows to remove");
            return VMValue("");
        }
        offsets.pop_back();
        storeFrameOffsets(ctl, "rows", offsets);
        balanceFrameOffsets(ctl,"rows",false);
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::frameBorder", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString())) {
            const std::string key = "frameBorder" + std::to_string(args[1].toInt());
            const std::string value = args.size() > 2 ? args[2].toString() : "dynamic";
            ctl->fields[key] = value;
            if (auto* object = ctl->scriptObject()) object->fields[key] = VMValue(value);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::frameMovable", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString())) {
            const std::string key = "frameMovable" + std::to_string(args[1].toInt());
            const std::string value = args.size() > 2 ? args[2].toString() : "dynamic";
            ctl->fields[key] = value;
            if (auto* object = ctl->scriptObject()) object->fields[key] = VMValue(value);
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiFrameSetCtrl::frameMinExtent", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString())) {
            const std::string key = "frameMinExtent" + std::to_string(args[1].toInt());
            const std::string value = std::to_string(std::max(0, args[2].toInt())) + " " +
                                      std::to_string(std::max(0, args[3].toInt()));
            ctl->fields[key] = value;
            if (auto* object = ctl->scriptObject()) object->fields[key] = VMValue(value);
        }
        return VMValue("");
    });
    tsInstance->registerNative("scrollToTag", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue("");
        const int tagId = args[1].toInt();
        float tagY = 0;
        auto position = ctl->mlTagPositions.find(tagId);
        if (position != ctl->mlTagPositions.end()) {
            tagY = position->second;
        } else {
            size_t markerAt=std::string::npos;
            for (size_t open=ctl->text.find("<tag:");open!=std::string::npos;
                 open=ctl->text.find("<tag:",open+5)) {
                const size_t close=ctl->text.find('>',open+5);
                if (close==std::string::npos) break;
                if (std::atoi(ctl->text.substr(open+5,close-open-5).c_str())==tagId) {
                    markerAt=open;
                    break;
                }
            }
            if (markerAt==std::string::npos) {
                Console::instance().printf(LogLevel::Warn,
                    "GuiMLTextCtrl::scrollToTag - tag id %d not found!",tagId);
                return VMValue("");
            }
            const float width=std::max(1.0f,ctl->extentX-4.0f);
            Renderer* renderer=Engine::instance().hasRenderer()?&Engine::instance().renderer():nullptr;
            Font* baseFont=renderer?renderer->getFont():nullptr;
            Font* font=baseFont;
            std::string fontName=font?font->fontName:"";
            int fontSize=font?font->fontSize:12;
            std::vector<std::pair<std::string,int>> fontStack;
            std::vector<float> tabStops;
            float leftMargin=0.0f,rightMargin=width,pen=0.0f;
            float clipRight=-1.0f;
            float lineTop=0.0f,lineHeight=baseFont?(float)baseFont->charHeight:12.0f;
            bool lineHasContent=false;
            auto measure=[&](const std::string& text) {
                return font?font->measure(text.c_str(),1.0f).x:(float)text.size()*8.0f;
            };
            auto breakLine=[&]() {
                lineTop+=lineHeight;
                lineHeight=baseFont?(float)baseFont->charHeight:12.0f;
                pen=leftMargin;
                lineHasContent=false;
            };
            auto parseMargin=[&](const std::string& value,bool percent) {
                const float parsed=std::strtof(value.c_str(),nullptr);
                return percent?width*parsed/100.0f:parsed;
            };
            auto placeText=[&](const std::string& run) {
                size_t cursor=0;
                while (cursor<run.size()) {
                    while (cursor<run.size()&&run[cursor]==' ') {
                        const float space=measure(" ");
                        if (pen>leftMargin&&pen+space>rightMargin) breakLine();
                        else pen+=space;
                        ++cursor;
                    }
                    if (cursor>=run.size()) break;
                    size_t end=run.find(' ',cursor);
                    if (end==std::string::npos) end=run.size();
                    const std::string word=run.substr(cursor,end-cursor);
                    const float wordWidth=measure(word);
                    if (clipRight>=0.0f) {
                        const float available=std::max(0.0f,std::min(rightMargin,clipRight)-pen);
                        float visibleWidth=0.0f;
                        size_t visibleChars=0;
                        while (visibleChars<word.size()) {
                            const float nextWidth=measure(word.substr(0,visibleChars+1));
                            if (nextWidth>available) break;
                            visibleWidth=nextWidth;
                            ++visibleChars;
                        }
                        pen+=visibleWidth;
                        lineHasContent|=visibleChars>0;
                        cursor=end;
                        continue;
                    }
                    if (pen+wordWidth>rightMargin) {
                        if (lineHasContent) { breakLine(); continue; }
                        size_t split=cursor;
                        float used=0.0f;
                        while (split<end) {
                            const float charWidth=measure(run.substr(split,1));
                            if (split>cursor&&pen+used+charWidth>rightMargin) break;
                            used+=charWidth;
                            ++split;
                            if (pen+used>rightMargin) break;
                        }
                        if (split==cursor) ++split;
                        pen+=used;
                        lineHasContent=true;
                        cursor=split;
                        if (cursor<end) breakLine();
                    } else {
                        pen+=wordWidth;
                        lineHasContent=true;
                        cursor=end;
                    }
                }
            };
            for (size_t i=0;i<markerAt;) {
                if (ctl->text[i]=='<') {
                    const size_t close=TextLayout::richTagEnd(ctl->text,i);
                    if (close!=std::string::npos&&close<markerAt) {
                        const std::string rawTag=ctl->text.substr(i+1,close-i-1);
                        const std::string tag=lowerName(rawTag);
                        if (tag=="br"||tag=="br/"||tag=="br /") breakLine();
                        else if (tag.rfind("font:",0)==0) {
                            const std::string descriptor=rawTag.substr(5);
                            const size_t colon=descriptor.rfind(':');
                            if (colon!=std::string::npos) {
                                fontName=descriptor.substr(0,colon);
                                fontSize=std::max(1,std::atoi(descriptor.c_str()+colon+1));
                                font=renderer?renderer->getFont(fontName.c_str(),fontSize):baseFont;
                                if (!font) font=baseFont;
                                if (font) lineHeight=std::max(lineHeight,(float)font->charHeight);
                            }
                        } else if (tag=="spush") fontStack.emplace_back(fontName,fontSize);
                        else if (tag=="spop"&&!fontStack.empty()) {
                            fontName=fontStack.back().first; fontSize=fontStack.back().second; fontStack.pop_back();
                            font=renderer?renderer->getFont(fontName.c_str(),fontSize):baseFont;
                            if (!font) font=baseFont;
                            if (font) lineHeight=std::max(lineHeight,(float)font->charHeight);
                        } else if (tag.rfind("lmargin%:",0)==0) {
                            leftMargin=parseMargin(rawTag.substr(9),true);
                            if (!lineHasContent||pen<leftMargin) pen=leftMargin;
                        } else if (tag.rfind("lmargin:",0)==0) {
                            leftMargin=parseMargin(rawTag.substr(8),false);
                            if (!lineHasContent||pen<leftMargin) pen=leftMargin;
                        } else if (tag.rfind("rmargin%:",0)==0)
                            rightMargin=std::min(width,parseMargin(rawTag.substr(9),true));
                        else if (tag.rfind("rmargin:",0)==0)
                            rightMargin=std::min(width,parseMargin(rawTag.substr(8),false));
                        else if (tag.rfind("tab:",0)==0) {
                            tabStops.clear();
                            std::string values=rawTag.substr(4),value;
                            for (char c:values) {
                                if (c==',') { if (!value.empty()) tabStops.push_back(std::strtof(value.c_str(),nullptr)); value.clear(); }
                                else value+=c;
                            }
                            if (!value.empty()) tabStops.push_back(std::strtof(value.c_str(),nullptr));
                        } else if (tag.rfind("clip%:",0)==0) {
                            clipRight=pen+width*std::strtof(rawTag.substr(6).c_str(),nullptr)/100.0f;
                        } else if (tag.rfind("clip:",0)==0) {
                            clipRight=pen+std::strtof(rawTag.substr(5).c_str(),nullptr);
                        } else if (tag=="/clip") {
                            clipRight=-1.0f;
                        } else if (tag=="sbreak") {
                            breakLine();
                        } else if (tag.rfind("bitmap:",0)==0) {
                            Texture* bitmap=renderer?renderer->loadTexture(rawTag.substr(7).c_str()):nullptr;
                            const float bitmapWidth=bitmap?(float)bitmap->width:0.0f;
                            if (bitmap) lineHeight=std::max(lineHeight,(float)bitmap->height);
                            if (pen+bitmapWidth>rightMargin&&lineHasContent) breakLine();
                            pen+=bitmapWidth; lineHasContent=true;
                        }
                        i=close+1;
                        continue;
                    }
                }
                if (ctl->text[i]=='\n') { breakLine(); ++i; continue; }
                if (ctl->text[i]=='\t') {
                    const auto next=std::find_if(tabStops.begin(),tabStops.end(),[&](float stop) { return stop>pen; });
                    pen=next!=tabStops.end()?*next:pen+measure(" ");
                    ++i; continue;
                }
                // A literal '<' must advance just like any other text.
                size_t end=i+1;
                while (end<markerAt&&ctl->text[end]!='<'&&ctl->text[end]!='\n'&&ctl->text[end]!='\t') ++end;
                placeText(ctl->text.substr(i,end-i));
                i=end;
            }
            tagY=lineTop;
        }
        GuiControl* content=ctl;
        GuiControl* scroll=ctl->parent;
        if (scroll&&scroll->className=="GuiScrollContentCtrl") {
            content=scroll;
            scroll=content->parent;
        }
        if (!scroll || scroll->className != "GuiScrollCtrl") return VMValue("");
        const float top = content->posY + tagY;
        if (top < scroll->scrollY) scroll->scrollY = top;
        else if (top + 1 > scroll->scrollY + scroll->extentY)
            scroll->scrollY = top + 1 - scroll->extentY;
        const float maxScroll = std::max(0.0f, scroll->contentH - scroll->extentY);
        scroll->scrollY = std::clamp(scroll->scrollY, 0.0f, maxScroll);
        return VMValue("");
    });
    tsInstance->registerNative("setVisible", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->visible = args[1].toBool();
                if (!ctl->visible && Engine::instance().guiRenderer().getFocused() == ctl)
                    Engine::instance().guiRenderer().makeFirstResponder(ctl->name, false);
                if (auto* obj = ctl->scriptObject())
                    obj->fields["visible"] = VMValue(ctl->visible ? "1" : "0");
                return VMValue(1);
            }
        }
        return VMValue(0);
    });
    tsInstance->registerNative("isVisible", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl ? (ctl->visible ? 1 : 0) : 0);
    });
    tsInstance->registerNative("getName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string objectName = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.name);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return VMValue(scriptObjectName(object));
        return VMValue(objectName);
    });
    tsInstance->registerNative("getClassName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string objectName = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.className);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return VMValue(object->className);
        return VMValue("");
    });
    tsInstance->registerNative("getShapeName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string objectName = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.shapeName);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return object->fields.count("shapeName") ? object->fields["shapeName"] :
                object->fields["shapeFile"];
        return VMValue("");
    });
    tsInstance->registerNative("getSkinName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string objectName = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.skinName);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return object->fields.count("skin") ? object->fields["skin"] :
                object->fields["skinName"];
        return VMValue("");
    });
    tsInstance->registerNative("getProfileName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string objectName = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.profileName);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return object->fields.count("profile") ? object->fields["profile"] :
                object->fields["profileName"];
        return VMValue("");
    });
    auto inventoryObject = [](const std::vector<VMValue>& args) -> ScriptObject* {
        return args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
    };
    tsInstance->registerNative("getInventory", [inventoryObject](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const auto state = ScriptEngine::instance().loadoutState();
        const auto item = state.inventory.find(args[1].toString());
        if (state.hasInventory)
            return VMValue(item == state.inventory.end() ? 0 : item->second);
        auto* object = inventoryObject(args);
        if (!object) return VMValue(0);
        return object->fields["inventory::" + args[1].toString()];
    });
    tsInstance->registerNative("setInventory", [inventoryObject](const auto& args) -> VMValue {
        if (args.size() < 3 || args[1].toString().empty()) return VMValue(0);
        (void)inventoryObject;
        return VMValue(ScriptEngine::instance().mutateInventory(
            args[0].toInt(), args[1].toString(), args[2].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("incInventory", [inventoryObject](const auto& args) -> VMValue {
        if (args.size() < 3 || args[1].toString().empty()) return VMValue(0);
        (void)inventoryObject;
        return VMValue(ScriptEngine::instance().mutateInventory(
            args[0].toInt(), args[1].toString(), args[2].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("decInventory", [inventoryObject](const auto& args) -> VMValue {
        if (args.size() < 3 || args[1].toString().empty()) return VMValue(0);
        (void)inventoryObject;
        return VMValue(ScriptEngine::instance().mutateInventory(
            args[0].toInt(), args[1].toString(), -args[2].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("maxInventory", [inventoryObject](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const auto state = ScriptEngine::instance().loadoutState();
        const auto item = state.maxInventory.find(args[1].toString());
        if (state.hasInventory)
            return VMValue(item == state.maxInventory.end() ? 0 : item->second);
        auto* object = inventoryObject(args);
        if (!object) return VMValue(0);
        return object->fields["maxInventory::" + args[1].toString()];
    });
    auto loadout = [](const auto& args) {
        const auto state = ScriptEngine::instance().loadoutState();
        const int slot = args.empty() ? -1 : args[0].toInt();
        auto weapon = state.weaponAmmo.find(slot);
        return std::pair<ScriptLoadoutState, int>(state,
            weapon == state.weaponAmmo.end() ? -1 : weapon->second);
    };
    tsInstance->registerNative("getWeaponAmmo", [loadout](const auto& args) -> VMValue {
        return VMValue(loadout(args).second);
    });
    tsInstance->registerNative("getAmmo", [loadout](const auto& args) -> VMValue {
        const auto state = ScriptEngine::instance().loadoutState();
        return VMValue(state.hasWeapons ? state.ammo : -1);
    });
    tsInstance->registerNative("getCurrentWeapon", [](const auto&) -> VMValue {
        const auto state = ScriptEngine::instance().loadoutState();
        return VMValue(state.hasWeapons ? state.currentWeapon : -1);
    });
    tsInstance->registerNative("getWeaponCount", [](const auto&) -> VMValue {
        const auto state = ScriptEngine::instance().loadoutState();
        return VMValue(state.hasWeapons ? state.weaponCount : 0);
    });
    tsInstance->registerNative("getBackpack", [](const auto&) -> VMValue {
        const auto state = ScriptEngine::instance().loadoutState();
        return VMValue(state.hasBackpack && state.backpackActive ? state.backpackIndex : -1);
    });
    tsInstance->registerNative("setWeaponAmmo", [](const auto& args) -> VMValue {
        if (args.size() < 3 || args[0].toInt() <= 0 || args[1].toInt() < 0 ||
            args[2].toInt() < -1) return VMValue(0);
        auto& engine = ScriptEngine::instance();
        const int objectId = args[0].toInt();
        const int slot = args[1].toInt();
        const int ammo = args[2].toInt();
        return VMValue(engine.mutateWeaponAmmo(objectId, slot, ammo) ? 1 : 0);
    });
    tsInstance->registerNative("setCurrentWeapon", [](const auto& args) -> VMValue {
        if (args.size() < 2 || args[1].toInt() < 0) return VMValue(0);
        auto& engine = ScriptEngine::instance();
        return VMValue(engine.mutateCurrentWeapon(args[0].toInt(), args[1].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("getDataBlock", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.datablockId);
        }
        // GameBase::getDataBlock: the datablock's id.
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str())) {
            const std::string block = ScriptEngine::instance().objectDataBlock(object);
            if (!block.empty()) return VMValue(std::atoi(block.c_str()));
        }
        return VMValue(0);
    });
    auto metadataObject = [](const std::vector<VMValue>& args, ScriptObjectState& state,
                             ScriptObject*& object) {
        object = nullptr;
        if (args.empty()) return false;
        const std::string name = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(name.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
            return true;
        object = ScriptEngine::instance().findObject(name.c_str());
        return object != nullptr;
    };
    auto classMatches = [](const std::string& actual, const std::string& wanted) {
        if (actual.empty() || wanted.empty()) return false;
        if (actual == wanted) return true;
        if (wanted == "SimObject") return true;
        if (wanted == "GameBase")
            return actual == "Player" || actual.ends_with("Vehicle") || actual.ends_with("Turret");
        if (wanted == "ShapeBase")
            return actual == "Player" || actual.ends_with("Vehicle") || actual.ends_with("Turret");
        return false;
    };
    tsInstance->registerNative("isMemberOfClass", [metadataObject, classMatches](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        ScriptObjectState state;
        ScriptObject* object = nullptr;
        if (!metadataObject(args, state, object)) return VMValue(0);
        const std::string actual = object ? object->className : state.className;
        return VMValue(classMatches(actual, args[1].toString()) ? 1 : 0);
    });
    tsInstance->registerNative("isTypeOf", [metadataObject, classMatches](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        ScriptObjectState state;
        ScriptObject* object = nullptr;
        if (!metadataObject(args, state, object)) return VMValue(0);
        if (args[1].type == VMValue::String) {
            const std::string actual = object ? object->className : state.className;
            return VMValue(classMatches(actual, args[1].toString()) ? 1 : 0);
        }
        if (object)
            return VMValue(object->fields.count("type") &&
                           object->fields.at("type").toInt() == args[1].toInt() ? 1 : 0);
        return VMValue(state.type == args[1].toInt() ? 1 : 0);
    });
    tsInstance->registerNative("objectCount", [](const auto&) -> VMValue {
        return VMValue((int32_t)ScriptEngine::instance().objects.size());
    });
    tsInstance->registerNative("getObjectCount", [](const auto&) -> VMValue {
        return VMValue((int32_t)ScriptEngine::instance().objects.size());
    });
    tsInstance->registerNative("setSensorGroupColor", [](const auto& args) -> VMValue {
        if (args.size() < 3) {
            Console::instance().printf(LogLevel::Warn,
                "setSensorGroupColor: expected group, target mask and color");
            return VMValue(0);
        }
        const int group = args[0].toInt();
        if (group < 0 || group >= 32) {
            Console::instance().printf(LogLevel::Warn,
                "setSensorGroupColor: invalid sensor group %d", group);
            return VMValue(0);
        }
        const uint32_t targetMask = args[1].toInt();
        std::istringstream values(args[2].toString());
        ColorF color{};
        if (!(values >> color.r >> color.g >> color.b >> color.a)) {
            Console::instance().printf(LogLevel::Warn,
                "setSensorGroupColor: invalid color '%s'", args[2].toString().c_str());
            return VMValue(0);
        }
        color.r /= 255.0f; color.g /= 255.0f;
        color.b /= 255.0f;
        color.a = color.a < 0.0f ? 1.0f : color.a / 255.0f;
        Engine::instance().game().setSensorGroupColor(group, targetMask, color);
        return VMValue(1);
    });
     tsInstance->registerNative("setTargetFriendlyMask", [](const auto& args) -> VMValue {
        if (args.size() < 2) {
            Console::instance().printf(LogLevel::Warn,
                "setTargetFriendlyMask: expected group and mask");
            return VMValue(0);
        }
        const int group = args[0].toInt();
        if (group < 0 || group >= 32) return VMValue(0);
        const std::string maskText = args[1].toString();
        char* end = nullptr;
        const unsigned long mask = std::strtoul(maskText.c_str(), &end, 0);
        if (!end || *end != '\0' || mask > 0xfffffffful) {
            Console::instance().printf(LogLevel::Warn,
                "setTargetFriendlyMask: invalid mask '%s'", maskText.c_str());
            return VMValue(0);
        }
        Engine::instance().game().setTargetFriendlyMask(group, (uint32_t)mask);
         return VMValue(1);
     });
    tsInstance->registerNative("setSensorGroupCount", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const int count = args[0].toInt();
        if (count < 0 || count > 32) return VMValue(0);
        Engine::instance().game().setSensorGroupCount(count);
        return VMValue(1);
    });
    auto setSensorGroupMask = [](const char* nativeName, const std::vector<VMValue>& args,
                                 auto setter) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int group = args[0].toInt();
        if (group < 0 || group >= 32) return VMValue(0);
        const std::string maskText = args[1].toString();
        char* end = nullptr;
        const unsigned long mask = std::strtoul(maskText.c_str(), &end, 0);
        if (!end || *end != '\0' || mask > 0xfffffffful) {
            Console::instance().printf(LogLevel::Warn,
                "%s: invalid mask '%s'", nativeName, maskText.c_str());
            return VMValue(0);
        }
        setter(group, (uint32_t)mask);
        return VMValue(1);
    };
    tsInstance->registerNative("setSensorGroupListenMask", [setSensorGroupMask](const auto& args) -> VMValue {
        return setSensorGroupMask("setSensorGroupListenMask", args,
            [](int group, uint32_t mask) {
                Engine::instance().game().setSensorGroupListenMask(group, mask);
            });
    });
    tsInstance->registerNative("setSensorGroupFriendlyMask", [setSensorGroupMask](const auto& args) -> VMValue {
        return setSensorGroupMask("setSensorGroupFriendlyMask", args,
            [](int group, uint32_t mask) {
                Engine::instance().game().setSensorGroupFriendlyMask(group, mask);
            });
    });
    tsInstance->registerNative("getMountedImage", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        ScriptObjectState state;
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        const int slot = args[1].toInt();
        if (slot < 0 || slot >= 8) return VMValue(0);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
            return VMValue(state.mountedImages[slot].datablockId);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["mountedImage::" + std::to_string(args[1].toInt())];
        std::string image;
        if (Engine::instance().game().world().getMissionObjectImage(
                args[0].toString(), slot, image)) return VMValue(image);
        return VMValue(0);
    });
    tsInstance->registerNative("setMountedImage", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        const int slot = args[1].toInt();
        const int datablock = args[2].toInt();
        if (!end || *end != '\0' || id <= 0 || slot < 0 || slot >= 8 || datablock < 0)
            return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateMountedImage(
            (int)id, slot, datablock) ? 1 : 0);
    });
    tsInstance->registerNative("getMountNodeObject", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        char* end = nullptr;
        const long id = std::strtol(args[0].toString().c_str(), &end, 10);
        const int slot = args[1].toInt();
        ScriptObjectState state;
        if (end && *end == '\0' && id > 0 && slot >= 0 && slot < 8 &&
            ScriptEngine::instance().objectState((int)id, state))
            return VMValue(state.mountedImages[slot].mountNodeObjectId);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["mountNode::" + args[1].toString()];
        return VMValue(0);
    });
    tsInstance->registerNative("getTransform", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        ScriptObjectState state;
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state)) {
            char value[160];
            snprintf(value, sizeof(value), "%g %g %g %g %g %g %g",
                     state.position.x, state.position.y, state.position.z,
                     state.rotation.x, state.rotation.y, state.rotation.z,
                     state.rotationW);
            return VMValue(value);
        }
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["transform"];
        std::string transform;
        if (Engine::instance().game().world().getMissionObjectTransform(
                args[0].toString(), transform))
            return VMValue(transform);
        return VMValue("");
    });
    // Mission object transforms are handled by World. Unknown/network-only
    // objects deliberately return failure rather than creating a shadow state.
    tsInstance->registerNative("getWorldBoxCenter", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str())) {
            auto it = object->fields.find("worldBoxCenter");
            if (it != object->fields.end()) return it->second;
            return object->fields["position"];
        }
        return VMValue("");
    });
    tsInstance->registerNative("getDamageState", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.state);
        }
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["damageState"];
        return VMValue("");
    });
    tsInstance->registerNative("setPoweredState", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (!object) return VMValue(0);
        object->fields["powered"] = VMValue(args[1].toBool() ? "1" : "0");
        return VMValue(1);
    });
    tsInstance->registerNative("isEnabled", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (!object) return VMValue(0);
        auto it = object->fields.find("enabled");
        return VMValue(it == object->fields.end() || it->second.toBool() ? 1 : 0);
    });
    tsInstance->registerNative("getDamageLevel", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0f);
        ScriptObjectState state;
        char* end = nullptr;
        const std::string name = args[0].toString();
        const long id = std::strtol(name.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 &&
            ScriptEngine::instance().objectState((int)id, state) && state.hasHealth) {
            const float maximum = state.hasMaxHealth ? state.maxHealth : 100.0f;
            return VMValue(ScriptStateParity::damageLevel(state.health, maximum));
        }
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["damageLevel"];
        return VMValue(0.0f);
    });
    tsInstance->registerNative("setDamageLevel", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto& engine = ScriptEngine::instance();
        const float damage = std::clamp(args[1].toFloat(), 0.0f, 1.0f);
        return VMValue(engine.mutateHealth(args[0].toInt(), (1.0f - damage) * 100.0f) ? 1 : 0);
    });
    tsInstance->registerNative("setHealth", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int objectId = args[0].toInt();
        const float health = args[1].toFloat();
        if (objectId <= 0 || !std::isfinite(health)) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateHealth(
            objectId, std::clamp(health, 0.0f, 100.0f)) ? 1 : 0);
    });
    auto applyDamageOrRepair = [](const auto& args, bool repair) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int objectId = args[0].toInt();
        const float amount = args[1].toFloat();
        if (objectId <= 0 || !std::isfinite(amount) || amount < 0.0f) return VMValue(0);
        ScriptObjectState state;
        if (!ScriptEngine::instance().objectState(objectId, state) || !state.hasHealth)
            return VMValue(0);
        const float health = std::clamp(state.health + (repair ? amount : -amount),
                                       0.0f, state.hasMaxHealth ? state.maxHealth : 100.0f);
        if (!ScriptEngine::instance().mutateHealth(objectId, health)) return VMValue(0);
            if (auto* ts = ScriptEngine::instance().ts()) {
                const std::string callback = state.className + (repair ? "::onRepair" : "::onDamage");
            std::string nativeCallback = callback;
            for (char& c : nativeCallback) c = (char)std::tolower((unsigned char)c);
            if (!state.className.empty() &&
                (ts->hasFunction(callback) || ts->getNatives().count(nativeCallback)))
                ts->callFunction(callback, {VMValue(objectId), VMValue(amount)});
        }
        return VMValue(1);
    };
    tsInstance->registerNative("damage", [applyDamageOrRepair](const auto& args) {
        return applyDamageOrRepair(args, false);
    });
    tsInstance->registerNative("repair", [applyDamageOrRepair](const auto& args) {
        return applyDamageOrRepair(args, true);
    });
    tsInstance->registerNative("setEnergyLevel", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int objectId = args[0].toInt();
        const float energy = args[1].toFloat();
        if (objectId <= 0 || !std::isfinite(energy)) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateEnergy(
            objectId, std::clamp(energy, 0.0f, 100.0f)) ? 1 : 0);
    });
    tsInstance->registerNative("getRepairRate", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0f);
        ScriptObjectState state;
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
            return VMValue(state.repairRate);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["repairRate"];
        return VMValue(0.0f);
    });
    tsInstance->registerNative("getSensorGroup", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(-1);
        ScriptObjectState state;
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
            return VMValue(state.sensorGroup);
        if (auto* object = ScriptEngine::instance().findObject(value.c_str()))
            return object->fields["sensorGroup"];
        return VMValue(-1);
    });
    tsInstance->registerNative("setRepairRate", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const int objectId = args[0].toInt();
        const float rate = args[1].toFloat();
        if (objectId <= 0 || !std::isfinite(rate) || rate < 0.0f) return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateRepairRate(objectId, rate) ? 1 : 0);
    });
    tsInstance->registerNative("getControllingClient", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["controllingClient"];
        return VMValue(0);
    });
    tsInstance->registerNative("isMounted", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["mounted"].toBool() ? VMValue(1) : VMValue(0);
        return VMValue(0);
    });
    tsInstance->registerNative("getType", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string name = args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(name.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state)) return VMValue(state.type);
        }
        if (auto* object = ScriptEngine::instance().findObject(name.c_str())) {
            auto field = object->fields.find("type");
            return field == object->fields.end() ? VMValue(0) : field->second;
        }
        return VMValue(0);
    });
    tsInstance->registerNative("getVelocity", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        ScriptObjectState state;
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state) &&
            state.hasVelocity) {
            char value[96];
            snprintf(value, sizeof(value), "%g %g %g", state.velocity.x,
                     state.velocity.y, state.velocity.z);
            return VMValue(value);
        }
        if (ShapeBase* shape=EngineObjects::get<ShapeBase>(objectName)) {
            Point3F velocity=shape->velocity;
            if (auto* player=dynamic_cast<PlayerObject*>(shape)) velocity=player->state.velocity;
            char value[96];
            std::snprintf(value,sizeof(value),"%g %g %g",velocity.x,velocity.y,velocity.z);
            return VMValue(value);
        }
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["velocity"];
        return VMValue("");
    });
    auto setVelocity = [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const std::string handle=args[0].toString();
        char* end = nullptr;
        const long id = std::strtol(handle.c_str(), &end, 10);
        Point3F velocity;
        if (args.size() == 2 ? !parseVector(args[1], velocity) : args.size() == 4) {
            if (args.size() == 4) velocity = {args[1].toFloat(), args[2].toFloat(), args[3].toFloat()};
            else return VMValue(0);
        } else if (args.size() != 2) return VMValue(0);
        if (!std::isfinite(velocity.x) || !std::isfinite(velocity.y) || !std::isfinite(velocity.z))
            return VMValue(0);
        if (end&&*end=='\0'&&id>0&&ScriptEngine::instance().mutateVelocity((int)id,velocity))
            return VMValue(1);
        if (ShapeBase* shape=EngineObjects::get<ShapeBase>(handle)) {
            if (auto* player=dynamic_cast<PlayerObject*>(shape)) player->setVelocity(velocity);
            else shape->velocity=velocity;
            if (shape->script)
                shape->script->fields["velocity"]=VMValue(std::to_string(velocity.x)+" "+
                    std::to_string(velocity.y)+" "+std::to_string(velocity.z));
            return VMValue(1);
        }
        if (auto* object=ScriptEngine::instance().findObject(handle.c_str())) {
            object->fields["velocity"]=VMValue(std::to_string(velocity.x)+" "+
                std::to_string(velocity.y)+" "+std::to_string(velocity.z));
            return VMValue(1);
        }
        return VMValue(0);
    };
    tsInstance->registerNative("setVelocity", setVelocity);
    auto threadMutation = [](const auto& args, int operation) -> VMValue {
        if (args.size() < 2 || args.size() > 3) return VMValue(0);
        char* end = nullptr;
        const long id = std::strtol(args[0].toString().c_str(), &end, 10);
        const int slot = args[1].toInt();
        if (!end || *end != '\0' || id <= 0 || slot < 0 || slot >= 4) return VMValue(0);
        if ((operation == 1 || operation == 4 || operation == 5) && args.size() < 3)
            return VMValue(0);
        return VMValue(ScriptEngine::instance().mutateThread(
            (int)id, slot, operation, args.size() > 2 ? args[2].toString() : "") ? 1 : 0);
    };
    tsInstance->registerNative("playThread", [threadMutation](const auto& args) {
        return threadMutation(args, 1);
    });
    tsInstance->registerNative("stopThread", [threadMutation](const auto& args) {
        return threadMutation(args, 2);
    });
    tsInstance->registerNative("pauseThread", [threadMutation](const auto& args) {
        return threadMutation(args, 3);
    });
    tsInstance->registerNative("setThreadDir", [threadMutation](const auto& args) {
        return threadMutation(args, 4);
    });
    tsInstance->registerNative("setThreadTimeScale", [threadMutation](const auto& args) {
        return threadMutation(args, 5);
    });
    tsInstance->registerNative("getThreadState", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        ScriptObjectState state;
        char* end = nullptr;
        const long id = std::strtol(args[0].toString().c_str(), &end, 10);
        const int slot = args[1].toInt();
        if (!end || *end != '\0' || id <= 0 || slot < 0 || slot >= 4 ||
            !ScriptEngine::instance().objectState((int)id, state) || !state.threads[slot].valid)
            return VMValue(0);
        return VMValue(state.threads[slot].state);
    });
    vmInstance->registerNativeFunction("setVelocity", setVelocity);
    vmInstance->registerNativeFunction("playThread", [threadMutation](const auto& args) {
        return threadMutation(args, 1);
    });
    vmInstance->registerNativeFunction("stopThread", [threadMutation](const auto& args) {
        return threadMutation(args, 2);
    });
    vmInstance->registerNativeFunction("pauseThread", [threadMutation](const auto& args) {
        return threadMutation(args, 3);
    });
    vmInstance->registerNativeFunction("setThreadDir", [threadMutation](const auto& args) {
        return threadMutation(args, 4);
    });
    vmInstance->registerNativeFunction("setThreadTimeScale", [threadMutation](const auto& args) {
        return threadMutation(args, 5);
    });
    vmInstance->registerNativeFunction("getThreadState", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        ScriptObjectState state;
        char* end = nullptr;
        const long id = std::strtol(args[0].toString().c_str(), &end, 10);
        const int slot = args[1].toInt();
        if (!end || *end != '\0' || id <= 0 || slot < 0 || slot >= 4 ||
            !ScriptEngine::instance().objectState((int)id, state) || !state.threads[slot].valid)
            return VMValue(0);
        return VMValue(state.threads[slot].state);
    });
    tsInstance->registerNative("getRotation", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("0 0 0 1");
        ScriptObjectState state;
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state)) {
            char value[128];
            snprintf(value, sizeof(value), "%g %g %g %g", state.rotation.x,
                     state.rotation.y, state.rotation.z, state.rotationW);
            return VMValue(value);
        }
        Point3F axis;
        float angle = 0.0f;
        if (Engine::instance().game().world().getMissionObjectRotation(objectName, axis, angle)) {
            char value[128];
            snprintf(value, sizeof(value), "%g %g %g %g", axis.x, axis.y, axis.z, angle);
            return VMValue(value);
        }
        if (auto* object = ScriptEngine::instance().findObject(objectName.c_str()))
            return object->fields["rotation"];
        return VMValue("0 0 0 1");
    });
    auto objectNumericState = [](const std::vector<VMValue>& args,
                                 float ScriptObjectState::*member,
                                 bool ScriptObjectState::*available,
                                 float fallback) -> VMValue {
        if (args.empty()) return VMValue(fallback);
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        ScriptObjectState state;
        if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
            return VMValue(state.*available ? state.*member : fallback);
        return VMValue(fallback);
    };
    tsInstance->registerNative("getHealth", [objectNumericState](const auto& args) {
        return objectNumericState(args, &ScriptObjectState::health,
                                   &ScriptObjectState::hasHealth, 0.0f);
    });
    tsInstance->registerNative("getMaxHealth", [objectNumericState](const auto& args) {
        return objectNumericState(args, &ScriptObjectState::maxHealth,
                                   &ScriptObjectState::hasMaxHealth, 0.0f);
    });
    tsInstance->registerNative("getEnergyLevel", [objectNumericState](const auto& args) {
        return objectNumericState(args, &ScriptObjectState::energy,
                                   &ScriptObjectState::hasEnergy, 0.0f);
    });
    tsInstance->registerNative("getEnergyPercent", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0f);
        ScriptObjectState state;
        char* end = nullptr;
        const std::string objectName = args[0].toString();
        const long id = std::strtol(objectName.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0 &&
            ScriptEngine::instance().objectState((int)id, state) && state.hasEnergy)
            return VMValue(ScriptStateParity::energyPercent(state.energy));
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->fields["energyPercent"];
        return VMValue(0.0f);
    });
    tsInstance->registerNative("isTargetVisible", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        ScriptObjectState target;
        char* end = nullptr;
        const std::string targetName = args[0].toString();
        const long targetId = std::strtol(targetName.c_str(), &end, 10);
        if (!end || *end != '\0' || targetId <= 0 ||
            !ScriptEngine::instance().objectState((int)targetId, target)) return VMValue(0);
        int listenerGroup = 0;
        ScriptObjectState listener;
        const int controlId = ScriptEngine::instance().controlObjectId();
        if (controlId > 0 && ScriptEngine::instance().objectState(controlId, listener))
            listenerGroup = listener.sensorGroup >= 0 ? listener.sensorGroup : 0;
        if (args.size() > 1) {
            const std::string listenerName = args[1].toString();
            const long listenerId = std::strtol(listenerName.c_str(), &end, 10);
            if (end && *end == '\0' && listenerId > 0 &&
                ScriptEngine::instance().objectState((int)listenerId, listener))
                listenerGroup = listener.sensorGroup >= 0 ? listener.sensorGroup : 0;
            else listenerGroup = args[1].toInt();
        }
        return VMValue(Engine::instance().game().isSensorGroupTargetVisible(
            listenerGroup, target.sensorGroup) ? 1 : 0);
    });
    tsInstance->registerNative("isAIControlled", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return VMValue(object->fields["aiControlled"].toBool() ? 1 : 0);
        return VMValue(0);
    });
    tsInstance->registerNative("setActive", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->active = args[1].toBool();
                if (!ctl->active && Engine::instance().guiRenderer().getFocused() == ctl)
                    Engine::instance().guiRenderer().makeFirstResponder(ctl->name, false);
                if (auto* obj = ctl->scriptObject())
                    obj->fields["active"] = VMValue(ctl->active ? "1" : "0");
                return VMValue(1);
            }
        }
        if (args.size() >= 2)
            return VMValue(Engine::instance().game().world().setMissionObjectEnabled(
                args[0].toString(), args[1].toBool()) ? 1 : 0);
        return VMValue(0);
    });
    tsInstance->registerNative("delete", [](const auto& args) -> VMValue {
        if (!args.empty()) {
             const std::string objName = args[0].toString();
             // An object the mission created is deleted as itself (the mission
             // file's records stand in only where the mission did not run).
             const auto missionOrder = ScriptEngine::instance().findObject(objName.c_str())
                 ? std::vector<std::string>{} : ScriptEngine::instance().missionDeletionOrder(objName);
             if (!missionOrder.empty()) {
                 for (const auto& name : missionOrder) {
                     auto it = std::find_if(ScriptEngine::instance().missionObjects().begin(),
                         ScriptEngine::instance().missionObjects().end(),
                         [&name](const ScriptMissionObject& object) { return object.name == name; });
                     if (it == ScriptEngine::instance().missionObjects().end()) continue;
                     const bool worldDeleted = ScriptEngine::instance().missionObjectsWorldBacked() &&
                         Engine::instance().game().deleteMissionObjectIfPresent(name);
                      if (!worldDeleted) {
                          const std::string callback = it->className + "::onRemove";
                          if (ScriptEngine::instance().ts()->hasFunction(callback))
                              ScriptEngine::instance().ts()->callFunction(callback, {VMValue(name)});
                      }
                      ScriptEngine::instance().ts()->cancelEventsForObject(name);
                  }
                 ScriptEngine::instance().removeMissionObjects(missionOrder);
                 return VMValue(1);
             }
              auto* obj = ScriptEngine::instance().findObject(objName.c_str());
               if (obj) {
                if (obj->className.find("Gui") == 0 || obj->className.find("Shell") == 0 ||
                    obj->className.find("Hud") == 0 || EngineClasses::isA(obj->className, "GuiControl")) {
                    Engine::instance().guiRenderer().removeControl(objName);
                }
                if (obj->className.find("Profile") != std::string::npos) return VMValue(1);
                 ScriptEngine::instance().deleteScriptObject(objName);
            }
            // Mission objects are not ScriptObject instances. Remove them
            // through World so schedules and lifecycle callbacks agree.
            if (!obj && Engine::instance().g) Engine::instance().game().world().deleteMissionObject(objName);
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setValue", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                // GuiControl's retail setScriptValue is a no-op; only its
                // concrete control subclasses define value semantics.
                if (ctl->className == "GuiControl") return VMValue(1);
                if (ctl->className == "GuiRadioCtrl" || ctl->className == "ShellRadioButton" || ctl->className == "GuiCheckBoxCtrl")
                    ctl->checked = args[1].toBool();
                else if (ctl->className == "ShellTabButton" || ctl->className == "GuiTabButton")
                    ctl->selected = args[1].toBool();  // T2 tabs: setValue(1/0) = select/deselect
                else if (ctl->className.find("Slider") != std::string::npos) {
                    // GuiSliderCtrl::setValue: a float clamped to the range
                    // (its 'range' field, which onWake may set before the
                    // control is laid out).
                    const std::string range = GuiShared::field(*ctl, "range");
                    float lo = ctl->sliderMin, hi = ctl->sliderMax;
                    if (!range.empty() && sscanf(range.c_str(), "%f %f", &lo, &hi) == 2) {
                        ctl->sliderMin = lo;
                        ctl->sliderMax = hi;
                    }
                    ctl->sliderValue = std::clamp((float)args[1].toDouble(), ctl->sliderMin, ctl->sliderMax);
                }
                else if (ctl->className == "GuiProgressCtrl" || ctl->className.find("Hud") == 0) {
                    ctl->hudValue = (float)args[1].toDouble();
                    ctl->hudValueSet = true;
                    ctl->fields["value"] = args[1].toString();
                }
                else if (ctl->className == "GuiBitmapCtrl" && args.size() >= 3) {
                    int x=args[1].toInt(),y=args[2].toInt();
                    if (Engine::instance().hasRenderer()&&!ctl->bitmap.empty()) {
                        const std::string path=ctl->bitmap.rfind("textures/",0)==0
                            ?ctl->bitmap:"textures/"+ctl->bitmap;
                        if (Texture* bitmap=Engine::instance().renderer().loadTexture(path.c_str());
                            bitmap&&bitmap->loaded) {
                            x=guiBitmapStartOffset(x,bitmap->width);
                            y=guiBitmapStartOffset(y,bitmap->height);
                        } else {
                            x=guiBitmapStartOffset(x,0);
                            y=guiBitmapStartOffset(y,0);
                        }
                    } else {
                        x=guiBitmapStartOffset(x,0);
                        y=guiBitmapStartOffset(y,0);
                    }
                    ctl->fields["bitmapStartPoint"] = std::to_string(x) + " " + std::to_string(y);
                    return VMValue(1);
                }
                else if (ctl->className.find("Window") != std::string::npos && args.size() >= 4) {
                    ctl->posX = (float)args[1].toInt();
                    ctl->posY = (float)args[2].toInt();
                    if (args.size() >= 5) { ctl->extentX = (float)args[3].toInt(); ctl->extentY = (float)args[4].toInt(); }
                }
                else
                    ctl->text = args[1].toString();
                if (auto* obj = ctl->scriptObject())
                    obj->fields["value"] = VMValue(args[1].toString());
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("replaceText", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        ctl->replaceMenuTextOnSelect = args[1].toBool();
        ctl->fields["replaceText"] = args[1].toString();
        if (auto* object = ctl->scriptObject())
            object->fields["replaceText"] = VMValue(args[1].toString());
        return VMValue(1);
    });
    tsInstance->registerNative("getValue", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        // GuiControl's default getScriptValue returns NULL in retail.
        if (ctl->className == "GuiControl") return VMValue("");
        if (ctl->className.find("Slider") != std::string::npos)
            return VMValue(ctl->sliderValue);  // GuiSliderCtrl::getValue: the value in its range
        if (ctl->className == "GuiProgressCtrl" || ctl->className.find("Hud") == 0)
            return VMValue(ctl->hudValueSet ? ctl->hudValue : 0.0f);
        if (ctl->className.find("CheckBox") != std::string::npos || ctl->className.find("Radio") != std::string::npos || ctl->className.find("Toggle") != std::string::npos)
            return VMValue(ctl->checked ? 1 : 0);
        if (ctl->selectedRow >= 0 && ctl->selectedRow < (int)ctl->listRows.size())
            return VMValue(ctl->listRows[ctl->selectedRow]);
        return VMValue(ctl->text);
    });
    tsInstance->registerNative("getExtent", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("0 0");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("0 0");
        return VMValue(std::to_string((int)ctl->extentX) + " " + std::to_string((int)ctl->extentY));
    });
    tsInstance->registerNative("GuiControl::getMinExtent", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("0 0");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("0 0");
        return VMValue(std::to_string((int)ctl->minExtentX) + " " + std::to_string((int)ctl->minExtentY));
    });
    auto terrainPreviewPoint = [getListCtrl](const auto& args, const char* key) {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        float x = 0.0f, y = 0.0f;
        if (ctl) {
            x = (float)std::atof(ctl->fields[(std::string(key) + "X").c_str()].c_str());
            y = (float)std::atof(ctl->fields[(std::string(key) + "Y").c_str()].c_str());
        }
        return std::pair<GuiControl*, std::pair<float, float>>(ctl, {x, y});
    };
    tsInstance->registerNative("GuiTerrPreviewCtrl::getOrigin", [terrainPreviewPoint](const auto& args) -> VMValue {
        auto [ctl, point] = terrainPreviewPoint(args, "terrainPreviewOrigin");
        char value[64];
        std::snprintf(value, sizeof(value), "%f %f", (double)point.first, (double)-point.second);
        return VMValue(ctl ? value : "0.000000 0.000000");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::getRoot", [terrainPreviewPoint](const auto& args) -> VMValue {
        auto [ctl, point] = terrainPreviewPoint(args, "terrainPreviewRoot");
        char value[64];
        std::snprintf(value, sizeof(value), "%f %f", (double)point.first, (double)-point.second);
        return VMValue(ctl ? value : "0.000000 0.000000");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::setOrigin", [getListCtrl, updateTerrainPreview](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                const float x = args[1].toFloat(), y = args[2].toFloat();
                if (!std::isfinite(x) || !std::isfinite(y)) return VMValue("");
                ctl->fields["terrainPreviewOriginX"] = std::to_string(x);
                ctl->fields["terrainPreviewOriginY"] = std::to_string(-y);
                updateTerrainPreview(ctl);
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::setRoot", [getListCtrl, updateTerrainPreview](const auto& args) -> VMValue {
        if (!args.empty()) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                const double x = std::atof(ctl->fields["terrainPreviewRootX"].c_str()) +
                                 std::atof(ctl->fields["terrainPreviewOriginX"].c_str());
                const double y = std::atof(ctl->fields["terrainPreviewRootY"].c_str()) +
                                 std::atof(ctl->fields["terrainPreviewOriginY"].c_str());
                ctl->fields["terrainPreviewRootX"] = std::to_string(x);
                ctl->fields["terrainPreviewRootY"] = std::to_string(y);
                ctl->fields["terrainPreviewOriginX"] = "0";
                ctl->fields["terrainPreviewOriginY"] = "0";
                updateTerrainPreview(ctl);
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiTerrPreviewCtrl::reset", [getListCtrl, updateTerrainPreview](const auto& args) -> VMValue {
        if (!args.empty()) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                ctl->fields["terrainPreviewRootX"] = "0";
                ctl->fields["terrainPreviewRootY"] = "0";
                ctl->fields["terrainPreviewOriginX"] = "0";
                ctl->fields["terrainPreviewOriginY"] = "0";
                updateTerrainPreview(ctl);
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("GuiMLTextCtrl::addText", [getListCtrl,scrollToControlTop](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->text += args[1].toString();
            ctl->mlTagPositions.clear();
            if (args.size() > 2 && args[2].toBool()) {
                ctl->cursorPos = 0;
                scrollToControlTop(ctl);
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("GuiMLTextCtrl::setCursorPosition", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int position = args.size() > 1 ? args[1].toInt() : 0;
        const int length=(int)ctl->text.size();
        if (position < 0) {
            ctl->cursorPos = 0;
            return VMValue(1);
        }
        if (length>0&&position>=length-1) {
            ctl->cursorPos = length;
            return VMValue(1);
        }
        ctl->cursorPos = std::min(position,length);
        return VMValue(0);
    });
    tsInstance->registerNative("getPosition", [getListCtrl, getPosition](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("0 0");
        char* end = nullptr;
        const std::string value = args[0].toString();
        const long id = std::strtol(value.c_str(), &end, 10);
        if (end && *end == '\0' && id > 0) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState((int)id, state)) {
                char position[96];
                snprintf(position, sizeof(position), "%g %g %g", state.position.x,
                         state.position.y, state.position.z);
                return VMValue(position);
            }
            return VMValue("0 0 0");
        }
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return getPosition(args);
        return VMValue(std::to_string((int)ctl->posX) + " " + std::to_string((int)ctl->posY));
    });
    tsInstance->registerNative("getGroup", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (ctl && ctl->parent) return VMValue(ctl->parent->name);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return object->internals["__parent"];
        return VMValue("");
    });
    auto allocateTreeItemId=[](GuiControl* tree) {
        if (!tree) return 0;
        if (!tree->freeTreeItemIds.empty()) {
            const int id=tree->freeTreeItemIds.back();
            tree->freeTreeItemIds.pop_back();
            return id;
        }
        return tree->nextTreeItemId++;
    };
    tsInstance->registerNative("getChild", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int index = args[1].toInt();
        if (ctl && ctl->className == "GuiTreeView") {
            for (const auto& item : ctl->treeItems)
                if (item.parent == index) return VMValue(item.id);
            return VMValue(0);
        }
        if (!ctl || index < 0 || index >= (int)ctl->children.size()) return VMValue("");
        return VMValue(ctl->children[index]->name);
    });
    tsInstance->registerNative("getObject", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int index = args[1].toInt();
        if (ctl) {
            if (ctl->className == "GuiTreeView") {
                for (const auto& item : ctl->treeItems)
                    if (item.parent == index) return VMValue(item.id);
                return VMValue(0);
            }
            if (index < 0 || index >= (int)ctl->children.size()) return VMValue("");
            return VMValue(ctl->children[index]->name);
        }
        if (auto* group = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return group->internals["__child" + std::to_string(index)];
        return VMValue("");
    });
    tsInstance->registerNative("getCount", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) {
            if (auto* group = ScriptEngine::instance().findObject(args[0].toString().c_str()))
                return VMValue(group->internals["__childCount"].toInt());
            return VMValue(0);
        }
        if (ctl->className == "GuiTreeView") return VMValue((int32_t)ctl->treeItems.size());
        if (!ctl->children.empty()) return VMValue((int32_t)ctl->children.size());
        if (!ctl->menuItems.empty()) return VMValue((int32_t)ctl->menuItems.size());
        return VMValue((int32_t)ctl->listRows.size());
    });
    tsInstance->registerNative("GuiTreeViewCtrl::getItemCount", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl ? (int)ctl->treeItems.size() : 0);
    });
    tsInstance->registerNative("GuiTreeViewCtrl::getParent", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        for (const auto& item : ctl->treeItems)
            if (item.id == id) return VMValue(item.parent);
        return VMValue(0);
    });
    tsInstance->registerNative("getFirstRootItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        for (const auto& item : ctl->treeItems)
            if (item.parent == 0) return VMValue(item.id);
        return VMValue(0);
    });
    tsInstance->registerNative("insertItem", [getListCtrl,allocateTreeItemId](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        const int parent = args[1].toInt();
        if (parent < 0 || (parent != 0 && std::none_of(ctl->treeItems.begin(), ctl->treeItems.end(),
                [parent](const GuiControl::TreeItem& item) { return item.id == parent; })))
            return VMValue(0);
        const int id = allocateTreeItemId(ctl);
        GuiControl::TreeItem item{id,parent,args[2].toString(),
                                  args.size()>3?args[3].toString():std::string(),false};
        // Retail's insertItem takes normalImage and expandedImage but ignores
        // them: every item gets image 0, and 1 when expanded.
        item.normalImage=0;
        item.expandedImage=1;
        ctl->treeItems.push_back(std::move(item));
        return VMValue(id);
    });
    tsInstance->registerNative("getNextSibling", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        int parent = 0; bool found = false;
        for (const auto& item : ctl->treeItems) {
            if (item.id == args[1].toInt()) { parent = item.parent; found = true; break; }
        }
        if (!found) return VMValue(0);
        bool after = false;
        for (const auto& item : ctl->treeItems) {
            if (item.parent != parent) continue;
            if (after) return VMValue(item.id);
            if (item.id == args[1].toInt()) after = true;
        }
        return VMValue(0);
    });
    tsInstance->registerNative("getPrevSibling", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        int parent = -1; int previous = 0;
        for (const auto& item : ctl->treeItems)
            if (item.id == args[1].toInt()) { parent = item.parent; break; }
        if (parent < 0) return VMValue(0);
        for (const auto& item : ctl->treeItems) {
            if (item.parent != parent) continue;
            if (item.id == args[1].toInt()) return VMValue(previous);
            previous = item.id;
        }
        return VMValue(0);
    });
    tsInstance->registerNative("getItemText", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue("");
        for (const auto& item : ctl->treeItems)
            if (item.id == args[1].toInt()) return VMValue(item.text);
        return VMValue("");
    });
    tsInstance->registerNative("getItemValue", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue("");
        for (const auto& item : ctl->treeItems)
            if (item.id == args[1].toInt()) return VMValue(item.data);
        return VMValue("");
    });
    tsInstance->registerNative("CreatorTree::addGroup", [getListCtrl,allocateTreeItemId](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue(-1);
        auto* tree=getListCtrl(args[0].toString());
        if (!tree||tree->className!="GuiTreeView") return VMValue(-1);
        const int parent=args[1].toInt();
        if (parent!=0&&std::none_of(tree->treeItems.begin(),tree->treeItems.end(),
            [parent](const GuiControl::TreeItem& item) { return item.id==parent&&item.isGroup; })) return VMValue(-1);
        for (const auto& item:tree->treeItems)
            if (item.parent==parent&&item.isGroup&&strcasecmp(item.text.c_str(),args[2].toString().c_str())==0)
                return VMValue(item.id);
        const int id=allocateTreeItemId(tree);
        tree->treeItems.push_back({id,parent,args[2].toString(),"",true,true});
        return VMValue(id);
    });
    tsInstance->registerNative("CreatorTree::addItem", [getListCtrl,allocateTreeItemId](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue(-1);
        auto* tree=getListCtrl(args[0].toString());
        if (!tree||tree->className!="GuiTreeView") return VMValue(-1);
        const int parent=args[1].toInt();
        if (std::none_of(tree->treeItems.begin(),tree->treeItems.end(),
            [parent](const GuiControl::TreeItem& item) { return item.id==parent&&item.isGroup; })) return VMValue(-1);
        const int id=allocateTreeItemId(tree);
        tree->treeItems.push_back({id,parent,args[2].toString(),args[3].toString(),false,false});
        return VMValue(id);
    });
    tsInstance->registerNative("CreatorTree::getName", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* tree=getListCtrl(args[0].toString());
        if (!tree) return VMValue("");
        for (const auto& item:tree->treeItems) if (item.id==args[1].toInt()) return VMValue(item.text);
        return VMValue("");
    });
    tsInstance->registerNative("CreatorTree::getParent", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(-1);
        auto* tree=getListCtrl(args[0].toString());
        if (!tree) return VMValue(-1);
        for (const auto& item:tree->treeItems) if (item.id==args[1].toInt()) return VMValue(item.parent);
        return VMValue(-1);
    });
    tsInstance->registerNative("CreatorTree::getSelected", [getListCtrl](const auto& args) -> VMValue {
        auto* tree=getListCtrl(args.empty()?"":args[0].toString());
        return VMValue(tree&&tree->selectedTreeItem!=0?tree->selectedTreeItem:-1);
    });
    tsInstance->registerNative("CreatorTree::getValue", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue("");
        auto* tree=getListCtrl(args[0].toString());
        if (!tree) return VMValue("");
        for (const auto& item:tree->treeItems) if (item.id==args[1].toInt()) return VMValue(item.data);
        return VMValue("");
    });
    tsInstance->registerNative("CreatorTree::isGroup", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        auto* tree=getListCtrl(args[0].toString());
        if (!tree) return VMValue(0);
        for (const auto& item:tree->treeItems) if (item.id==args[1].toInt()) return VMValue(item.isGroup?1:0);
        return VMValue(0);
    });
    tsInstance->registerNative("CreatorTree::fileNameMatch", [](const auto& args) -> VMValue {
        if (args.size()<4) return VMValue(0);
        std::string world=args[1].toString(),type=args[2].toString(),filename=args[3].toString();
        if (world.empty()||filename.size()<type.size()+1) return VMValue(0);
        auto fold=[](char c) { return (char)std::tolower((unsigned char)c); };
        if (fold(filename[0])!=fold(world[0])) return VMValue(0);
        for (size_t i=0;i<type.size();++i) if (fold(filename[i+1])!=fold(type[i])) return VMValue(0);
        return VMValue(1);
    });
    tsInstance->registerNative("CreatorTree::clear", [getListCtrl](const auto& args) -> VMValue {
        if (auto* tree=getListCtrl(args.empty()?"":args[0].toString())) {
            tree->treeItems.clear(); tree->freeTreeItemIds.clear();
            tree->selectedTreeItem=0; tree->nextTreeItemId=1;
        }
        return VMValue("");
    });
    tsInstance->registerNative("editItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        for (auto& item : ctl->treeItems) {
            if (item.id == args[1].toInt()) {
                item.text = args[2].toString();
                item.data = args[3].toString();
                return VMValue(1);
            }
        }
        return VMValue(0);
    });
    tsInstance->registerNative("selectItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        const int id = args[1].toInt();
        if (std::none_of(ctl->treeItems.begin(), ctl->treeItems.end(),
                         [id](const GuiControl::TreeItem& item) { return item.id == id; }))
            return VMValue(0);
        const bool select = args.size() < 3 || args[2].toBool();
        if (select) ctl->selectedTreeItem = id;
        else if (ctl->selectedTreeItem == id) ctl->selectedTreeItem = 0;
        return VMValue(1);
    });
    tsInstance->registerNative("getSelectedItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        return ctl && ctl->className == "GuiTreeView" ? VMValue(ctl->selectedTreeItem) : VMValue(0);
    });
    tsInstance->registerNative("expandItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        for (auto& item : ctl->treeItems)
            if (item.id == args[1].toInt()) {
                item.expanded = args.size() < 3 || args[2].toBool();
                return VMValue(1);
            }
        return VMValue(0);
    });
    tsInstance->registerNative("collapseItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        for (auto& item : ctl->treeItems)
            if (item.id == args[1].toInt()) { item.expanded = false; return VMValue(1); }
        return VMValue(0);
    });
    tsInstance->registerNative("removeItem", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        const int id = args[1].toInt();
        if (id == 0) {
            ctl->treeItems.clear();
            ctl->freeTreeItemIds.clear();
            ctl->selectedTreeItem = 0;
            ctl->nextTreeItemId = 1;
            return VMValue(1);
        }
        if (std::none_of(ctl->treeItems.begin(), ctl->treeItems.end(),
                         [id](const GuiControl::TreeItem& item) { return item.id == id; }))
            return VMValue(0);
        std::set<int> doomed{id};
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& item : ctl->treeItems)
                if (doomed.count(item.parent) && doomed.insert(item.id).second) changed = true;
        }
        for (auto item=doomed.rbegin();item!=doomed.rend();++item)
            ctl->freeTreeItemIds.push_back(*item);
        ctl->treeItems.erase(std::remove_if(ctl->treeItems.begin(), ctl->treeItems.end(),
            [&](const GuiControl::TreeItem& item) { return doomed.count(item.id) != 0; }),
            ctl->treeItems.end());
        if (doomed.count(ctl->selectedTreeItem)) ctl->selectedTreeItem = 0;
        return VMValue(1);
    });
    tsInstance->registerNative("moveItemUp", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        const int id = args[1].toInt();
        int itemIndex = -1, parent = 0;
        for (int i = 0; i < (int)ctl->treeItems.size(); ++i)
            if (ctl->treeItems[i].id == id) { itemIndex = i; parent = ctl->treeItems[i].parent; break; }
        if (itemIndex < 0) return VMValue(0);
        auto subtreeEnd = [&](int start) {
            int end = start + 1;
            while (end < (int)ctl->treeItems.size()) {
                int ancestor = ctl->treeItems[end].parent;
                bool descendant = false;
                while (ancestor != 0) {
                    if (ancestor == ctl->treeItems[start].id) { descendant = true; break; }
                    auto it = std::find_if(ctl->treeItems.begin(), ctl->treeItems.end(),
                        [&](const GuiControl::TreeItem& item) { return item.id == ancestor; });
                    if (it == ctl->treeItems.end()) break;
                    ancestor = it->parent;
                }
                if (!descendant) break;
                ++end;
            }
            return end;
        };
        int previous = -1;
        for (int i = 0; i < itemIndex; ++i)
            if (ctl->treeItems[i].parent == parent) previous = i;
        if (previous >= 0) {
            const int previousEnd = subtreeEnd(previous);
            const int itemEnd = subtreeEnd(itemIndex);
            const auto previousBlockEnd = ctl->treeItems.begin() + previousEnd;
            const auto itemBlockBegin = ctl->treeItems.begin() + itemIndex;
            const auto itemBlockEnd = ctl->treeItems.begin() + itemEnd;
            std::vector<GuiControl::TreeItem> previousBlock(ctl->treeItems.begin() + previous,
                                                            previousBlockEnd);
            std::vector<GuiControl::TreeItem> itemBlock(itemBlockBegin, itemBlockEnd);
            ctl->treeItems.erase(ctl->treeItems.begin() + previous, itemBlockEnd);
            ctl->treeItems.insert(ctl->treeItems.begin() + previous, itemBlock.begin(), itemBlock.end());
            ctl->treeItems.insert(ctl->treeItems.begin() + previous + itemBlock.size(),
                                  previousBlock.begin(), previousBlock.end());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("moveItemDown", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || ctl->className != "GuiTreeView") return VMValue(0);
        const int id = args[1].toInt();
        int itemIndex = -1, parent = 0;
        for (int i = 0; i < (int)ctl->treeItems.size(); ++i)
            if (ctl->treeItems[i].id == id) { itemIndex = i; parent = ctl->treeItems[i].parent; break; }
        if (itemIndex < 0) return VMValue(0);
        auto subtreeEnd = [&](int start) {
            int end = start + 1;
            while (end < (int)ctl->treeItems.size()) {
                int ancestor = ctl->treeItems[end].parent;
                bool descendant = false;
                while (ancestor != 0) {
                    if (ancestor == ctl->treeItems[start].id) { descendant = true; break; }
                    auto it = std::find_if(ctl->treeItems.begin(), ctl->treeItems.end(),
                        [&](const GuiControl::TreeItem& item) { return item.id == ancestor; });
                    if (it == ctl->treeItems.end()) break;
                    ancestor = it->parent;
                }
                if (!descendant) break;
                ++end;
            }
            return end;
        };
        const int itemEnd = subtreeEnd(itemIndex);
        int next = -1;
        for (int i = itemEnd; i < (int)ctl->treeItems.size(); ++i)
            if (ctl->treeItems[i].parent == parent) { next = i; break; }
        if (next >= 0) {
            const int nextEnd = subtreeEnd(next);
            std::vector<GuiControl::TreeItem> itemBlock(ctl->treeItems.begin() + itemIndex,
                                                        ctl->treeItems.begin() + itemEnd);
            std::vector<GuiControl::TreeItem> nextBlock(ctl->treeItems.begin() + next,
                                                        ctl->treeItems.begin() + nextEnd);
            ctl->treeItems.erase(ctl->treeItems.begin() + itemIndex,
                                 ctl->treeItems.begin() + nextEnd);
            ctl->treeItems.insert(ctl->treeItems.begin() + itemIndex, nextBlock.begin(), nextBlock.end());
            ctl->treeItems.insert(ctl->treeItems.begin() + itemIndex + nextBlock.size(),
                                  itemBlock.begin(), itemBlock.end());
            return VMValue(1);
        }
        return VMValue(0);
    });
    tsInstance->registerNative("scrollToTop", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                GuiControl* scroll=ctl;
                while (scroll&&scroll->className!="GuiScrollCtrl") scroll=scroll->parent;
                if (scroll) {
                    const float contentHeight=std::max(scroll->contentH,ctl->contentH);
                    scroll->scrollY=std::max(0.0f,contentHeight-scroll->extentY);
                } else if (ctl->className=="GuiScrollCtrl") {
                    ctl->scrollY=std::max(0.0f,ctl->contentH-ctl->extentY);
                } else {
                    ctl->scrollY = 0;
                }
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("scrollToBottom", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                if (ctl->className == "GuiScrollCtrl") {
                    ctl->scrollY = 0;
                    return VMValue(1);
                }
                float contentHeight = ctl->contentH;
                std::function<void(GuiControl*)> measure = [&](GuiControl* child) {
                    if (!child) return;
                    auto vectorIt = child->fields.find("messageVector");
                    if (vectorIt != child->fields.end()) {
                        if (auto* vector = ScriptEngine::instance().findObject(vectorIt->second.c_str()))
                            contentHeight = std::max(contentHeight,
                                vector->internals["__lineCount"].toInt() * 14.0f);
                    }
                    for (auto* nested : child->children) measure(nested);
                };
                measure(ctl);
                ctl->contentH = contentHeight;
                ctl->scrollY = std::max(0.0f, contentHeight - ctl->extentY);
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("GuiChunkedBitmapCtrl::setBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()>=2) {
            auto* ctl=getListCtrl(args[0].toString());
            if (ctl&&strcasecmp(ctl->className.c_str(),"GuiChunkedBitmapCtrl")==0) {
                ctl->bitmap=args[1].toString();
                if (auto* object=ctl->scriptObject()) object->fields["bitmap"]=VMValue(ctl->bitmap);
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("setBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->bitmap = args[1].toString();
                if (auto* obj = ctl->scriptObject())
                    obj->fields["bitmap"] = VMValue(ctl->bitmap);
            }
        }
        return VMValue(1);
    });
    auto hudSlot = [getListCtrl](const auto& args, int minArgs) -> std::pair<GuiControl*, int> {
        if ((int)args.size() < minArgs) return {nullptr, -1};
        auto* ctl = getListCtrl(args[0].toString());
        const int slot = args[1].toInt();
        if (!ctl || slot < 0 || slot >= 64) return {nullptr, -1};
        if ((int)ctl->hudSlots.size() <= slot) ctl->hudSlots.resize(slot + 1);
        return {ctl, slot};
    };
    tsInstance->registerNative("setWeaponBitmap", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        // Bitmap definitions cover every weapon type; only addWeapon marks a
        // slot visible when the player actually carries that weapon.
        ctl->hudSlots[slot].bitmap = args[2].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("setInventoryBitmap", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].bitmap = args[2].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("addWeapon", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].amount = args[2].toInt(); ctl->hudSlots[slot].visible = true;
        return VMValue(1);
    });
    tsInstance->registerNative("addInventory", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].amount = args[2].toInt(); ctl->hudSlots[slot].visible = true;
        return VMValue(1);
    });
    tsInstance->registerNative("removeWeapon", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 2);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].visible = false;
        return VMValue(1);
    });
    tsInstance->registerNative("removeInventory", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 2);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].visible = false;
        return VMValue(1);
    });
    tsInstance->registerNative("setAmmo", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].amount = args[2].toInt();
        return VMValue(1);
    });
    tsInstance->registerNative("setAmount", [hudSlot](const auto& args) -> VMValue {
        auto [ctl, slot] = hudSlot(args, 3);
        if (!ctl) return VMValue(0);
        ctl->hudSlots[slot].amount = args[2].toInt();
        return VMValue(1);
    });
    tsInstance->registerNative("setActiveWeapon", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->activeHudSlot = args[1].toInt();
            for (size_t i = 0; i < ctl->hudSlots.size(); ++i)
                ctl->hudSlots[i].active = (int)i == ctl->activeHudSlot;
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setBackGroundBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) if (auto* ctl = getListCtrl(args[0].toString())) ctl->fields["backgroundBitmap"] = args[1].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("setHighLightBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) if (auto* ctl = getListCtrl(args[0].toString())) ctl->fields["highlightBitmap"] = args[1].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("setInfiniteAmmoBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) if (auto* ctl = getListCtrl(args[0].toString())) ctl->fields["infiniteAmmoBitmap"] = args[1].toString();
        return VMValue(1);
    });
    // HudWeaponInvBase::reset: no items and no active slot (recordings.cs
    // rebuilds the weapon and inventory HUDs from the demo settings).
    tsInstance->registerNative("reset", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl || !EngineClasses::isA(ctl->className, "HudWeaponInvBase")) return VMValue(0);
        ctl->hudSlots.clear();
        ctl->activeHudSlot = -1;
        return VMValue(1);
    });
    // GuiTextEditCtrl caret and selection (ChatGui's nick tab-complete,
    // GameGui's server search field).
    tsInstance->registerNative("GuiTextEditCtrl::getCursorPos", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
        return VMValue(ctl ? ctl->cursorPos : 0);
    });
    tsInstance->registerNative("GuiTextEditCtrl::setCursorPos", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        ctl->cursorPos = std::clamp(args.size() > 1 ? args[1].toInt() : 0, 0, (int)ctl->text.size());
        return VMValue("");
    });
    tsInstance->registerNative("GuiTextEditCtrl::selectAll", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
        if (ctl && !ctl->text.empty()) {
            ctl->blockStart = 0;
            ctl->blockEnd = (int)ctl->text.size();
        }
        return VMValue("");
    });
    // GuiButtonBaseCtrl::performClick: the button's onAction as a click runs
    // it (a check box toggles first), then its command.
    tsInstance->registerNative("GuiButtonBaseCtrl::performClick", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
        if (!ctl || !ctl->active) return VMValue("");
        const std::string type = GuiShared::field(*ctl, "buttonType");
        if (ctl->className == "GuiCheckBoxCtrl" || strcasecmp(type.c_str(), "ToggleButton") == 0)
            ctl->checked = !ctl->checked;
        else if (ctl->className == "GuiRadioCtrl" || strcasecmp(type.c_str(), "RadioButton") == 0)
            ctl->checked = true;
        if (auto* ts = ScriptEngine::instance().ts())
            ts->callObjectMethod(ctl->name, "onAction", {});
        if (ctl->onClick) ctl->onClick();
        else if (!ctl->command.empty()) Console::instance().execute(ctl->command.c_str());
        return VMValue("");
    });
    // HudWeaponInvBase getters (recordings.cs saves the weapon and inventory
    // HUDs into a recording with them). Items are the bitmap definitions by
    // index; slots are the carried items (id and count), in index order.
    auto weaponHud = [getListCtrl](const auto& args) -> GuiControl* {
        if (args.empty()) return nullptr;
        auto* ctl = getListCtrl(args[0].toString());
        return ctl && EngineClasses::isA(ctl->className, "HudWeaponInvBase") ? ctl : nullptr;
    };
    auto hudBitmapField = [weaponHud](const char* field) {
        return [weaponHud, field](const auto& args) -> VMValue {
            auto* ctl = weaponHud(args);
            if (!ctl) return VMValue("");
            auto it = ctl->fields.find(field);
            return VMValue(it == ctl->fields.end() ? std::string() : it->second);
        };
    };
    tsInstance->registerNative("HudWeaponInvBase::getBackgroundBitmap", hudBitmapField("backgroundBitmap"));
    tsInstance->registerNative("HudWeaponInvBase::getHighLightBitmap", hudBitmapField("highlightBitmap"));
    tsInstance->registerNative("HudWeaponInvBase::getInfiniteBitmap", hudBitmapField("infiniteAmmoBitmap"));
    tsInstance->registerNative("HudWeaponInvBase::getNumItems", [weaponHud](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        return VMValue(ctl ? (int)ctl->hudSlots.size() : 0);
    });
    tsInstance->registerNative("HudWeaponInvBase::getItemBitmap", [weaponHud](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        const int i = args.size() > 1 ? args[1].toInt() : -1;
        if (!ctl || i < 0 || i >= (int)ctl->hudSlots.size()) return VMValue("");
        return VMValue(ctl->hudSlots[(size_t)i].bitmap);
    });
    tsInstance->registerNative("HudWeaponInvBase::getActiveItem", [weaponHud](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        return VMValue(ctl ? ctl->activeHudSlot : -1);
    });
    auto carried = [](const GuiControl& ctl) {
        std::vector<int> slots;
        for (size_t i = 0; i < ctl.hudSlots.size(); ++i)
            if (ctl.hudSlots[i].visible) slots.push_back((int)i);
        return slots;
    };
    tsInstance->registerNative("HudWeaponInvBase::getNumSlots", [weaponHud, carried](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        return VMValue(ctl ? (int)carried(*ctl).size() : 0);
    });
    tsInstance->registerNative("HudWeaponInvBase::getSlotId", [weaponHud, carried](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        if (!ctl) return VMValue(-1);
        const auto slots = carried(*ctl);
        const int i = args.size() > 1 ? args[1].toInt() : -1;
        return VMValue(i >= 0 && i < (int)slots.size() ? slots[(size_t)i] : -1);
    });
    tsInstance->registerNative("HudWeaponInvBase::getSlotCount", [weaponHud, carried](const auto& args) -> VMValue {
        auto* ctl = weaponHud(args);
        if (!ctl) return VMValue(-1);
        const auto slots = carried(*ctl);
        const int i = args.size() > 1 ? args[1].toInt() : -1;
        return VMValue(i >= 0 && i < (int)slots.size() ? ctl->hudSlots[(size_t)slots[(size_t)i]].amount : -1);
    });
    tsInstance->registerNative("setInfiniteAmountBitmap", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->fields["infiniteAmountBitmap"] = args[1].toString();
            ctl->fields["infiniteAmmoBitmap"] = args[1].toString();
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setActiveInventory", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->activeHudSlot = args[1].toInt();
            for (size_t i = 0; i < ctl->hudSlots.size(); ++i)
                ctl->hudSlots[i].active = (int)i == ctl->activeHudSlot;
        }
        return VMValue(1);
    });
    // GuiControl::isAwake: the control is in the canvas (its root is the
    // content or a pushed dialog).
    tsInstance->registerNative("isAwake", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& gui = Engine::instance().guiRenderer();
        GuiControl* ctl = gui.findControl(args[0].toString());
        if (!ctl) return VMValue(0);
        while (ctl->parent && ctl->parent->className != "GuiCanvas") ctl = ctl->parent;
        for (size_t i = 0; i < gui.dialogCount(); ++i)
            if (gui.getDialog(i) == ctl) return VMValue(1);
        return VMValue(0);
    });
    tsInstance->registerNative("clearAll", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->hudSlots.clear(); ctl->activeHudSlot = -1;
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setProfile", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            ScriptObject* profile = ScriptEngine::instance().findObject(args[1].toString().c_str());
            if (!profile || !EngineClasses::isA(profile->className, "GuiControlProfile")) return VMValue(1);
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->profileName = profile->name;
                if (auto* obj = ctl->scriptObject())
                    obj->fields["profile"] = VMValue(ctl->profileName);
            }
        }
        return VMValue(1);
    });
    // A signed setTime moves the reference relative to simulation time;
    // getTime returns the unsigned distance to that reference.
    tsInstance->registerNative("setTime", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                double minutes = args[1].toDouble();
                if (!std::isfinite(minutes)) minutes = 0.0;
                ctl->fields["clockAnchorSeconds"] = std::to_string(HudClock::anchor(SimState::simTime(), minutes));
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("getTime", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = args.empty() ? nullptr : getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        auto& engine = Engine::instance();
        // The script clock is also available in the shell and headless tests
        // before a Game exists. Only the actual demo HUD uses replay time.
        if (strcasecmp(ctl->name.c_str(), "clockHud") == 0 && engine.hasGame()) {
            const auto& game = engine.game();
            if (game.isDemoPlaying() && !game.isLiveClient())
                if (const auto* parser = game.getDemoParser())
                    if (const auto recorded = parser->clockAnchor())
                        return VMValue(HudClock::minutes(game.getDemoTime(), *recorded));
        }
        const auto anchor = ctl->fields.find("clockAnchorSeconds");
        return VMValue(HudClock::minutes(SimState::simTime(),
            anchor == ctl->fields.end() ? 0 : std::atof(anchor->second.c_str())));
    });
    tsInstance->registerNative("setSeparators", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) ctl->fields["separators"] = args[1].toString();
        }
        return VMValue(1);
    });
    tsInstance->registerNative("enableHorzSeparator", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) {
            if (auto* ctl = getListCtrl(args[0].toString()))
                ctl->fields["horzSeparator"] = "1";
        }
        return VMValue(1);
    });
    tsInstance->registerNative("disableHorzSeparator", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) {
            if (auto* ctl = getListCtrl(args[0].toString()))
                ctl->fields["horzSeparator"] = "0";
        }
        return VMValue(1);
    });
    auto messageVectorCount = [](ScriptObject* vector) {
        return vector ? vector->internals["__lineCount"].toInt() : 0;
    };
    auto refreshMessageVector = [](ScriptObject* vector) {
        if (!vector || !Engine::instance().hasGuiRenderer()) return;
        const int count=std::max(0,vector->internals["__lineCount"].toInt());
        std::string text;
        for (int i=0;i<count;++i) {
            if (i) text.push_back('\n');
            text+=vector->internals["__line"+std::to_string(i)].toString();
        }
        auto& gui=Engine::instance().guiRenderer();
        for (const auto& [id,object]:ScriptEngine::instance().objects) {
            if (!object || !EngineClasses::isA(object->className,"GuiMessageVectorCtrl")) continue;
            GuiControl* control=gui.findControl(object->name);
            if (!control) continue;
            auto attached=control->fields.find("messageVector");
            if (attached!=control->fields.end() && attached->second==vector->name)
                control->text=text;
        }
    };
    tsInstance->registerNative("MessageVector::getNumLines",
        [messageVectorCount](const auto& args) -> VMValue {
            if (args.empty()) return VMValue(0);
            return VMValue(messageVectorCount(
                ScriptEngine::instance().findObject(args[0].toString().c_str())));
        });
    tsInstance->registerNative("MessageVector::getLineText",
        [](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            const int index = args[1].toInt();
            if (!vector) return VMValue("");
            if (index < 0 || index >= vector->internals["__lineCount"].toInt()) {
                Console::instance().printf(LogLevel::Error,
                    "MessageVector::getLineText: line index out of range [%d]", index);
                return VMValue("");
            }
            return vector->internals["__line" + std::to_string(index)];
        });
    tsInstance->registerNative("MessageVector::getLineTag",
        [](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue(0);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            const int index = args[1].toInt();
            if (!vector) return VMValue(0);
            if (index < 0 || index >= vector->internals["__lineCount"].toInt()) {
                Console::instance().printf(LogLevel::Error,
                    "MessageVector::getLineTag: line index out of range [%d]", index);
                return VMValue(0);
            }
            return vector->internals["__lineTag" + std::to_string(index)];
        });
    tsInstance->registerNative("MessageVector::getLineIndexByTag",
        [](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue(-1);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue(-1);
            const int count = vector->internals["__lineCount"].toInt();
            const int tag = args[1].toInt();
            for (int i = 0; i < count; ++i)
                if (vector->internals["__lineTag" + std::to_string(i)].toInt() == tag)
                    return VMValue(i);
            return VMValue(-1);
        });
    tsInstance->registerNative("MessageVector::getLineTextByTag",
        [](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue("");
            const int count = vector->internals["__lineCount"].toInt();
            const int tag = args[1].toInt();
            for (int i = 0; i < count; ++i)
                if (vector->internals["__lineTag" + std::to_string(i)].toInt() == tag)
                    return vector->internals["__line" + std::to_string(i)];
            return VMValue("");
        });
    tsInstance->registerNative("MessageVector::insertLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.size() < 3) return VMValue(0);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue(0);
            const int count = vector->internals["__lineCount"].toInt();
            const int position = args[1].toInt();
            if (position < 0 || position > count) {
                Console::instance().printf(LogLevel::Error,"MessageVector::insertLine: invalid line index [%d]",position);
                return VMValue(0);
            }
            for (int i = count; i > position; --i) {
                vector->internals["__line" + std::to_string(i)] =
                    vector->internals["__line" + std::to_string(i - 1)];
                vector->internals["__lineTag" + std::to_string(i)] =
                    vector->internals["__lineTag" + std::to_string(i - 1)];
            }
            vector->internals["__line" + std::to_string(position)] = args[2];
            vector->internals["__lineTag" + std::to_string(position)] =
                args.size() > 3 ? args[3] : VMValue(0);
            vector->internals["__lineCount"] = VMValue(count + 1);
            refreshMessageVector(vector);
            return VMValue(1);
        });
    tsInstance->registerNative("MessageVector::deleteLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue(0);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue(0);
            const int count = vector->internals["__lineCount"].toInt();
            const int position = args[1].toInt();
            if (position < 0 || position >= count) {
                Console::instance().printf(LogLevel::Error,"MessageVector::deleteLine: invalid line index [%d]",position);
                return VMValue(0);
            }
            for (int i = position + 1; i < count; ++i) {
                vector->internals["__line" + std::to_string(i - 1)] =
                    vector->internals["__line" + std::to_string(i)];
                vector->internals["__lineTag" + std::to_string(i - 1)] =
                    vector->internals["__lineTag" + std::to_string(i)];
            }
            vector->internals.erase("__line" + std::to_string(count - 1));
            vector->internals.erase("__lineTag" + std::to_string(count - 1));
            vector->internals["__lineCount"] = VMValue(count - 1);
            refreshMessageVector(vector);
            return VMValue(1);
        });
    // ChannelVector: the IRC channel's member list (id, nick, flags per index).
    auto channelVector = [](const auto& args) -> ScriptObject* {
        if (args.empty()) return nullptr;
        return ScriptEngine::instance().findObject(args[0].toString().c_str());
    };
    auto memberKey = [](const char* field, int index) { return std::string("__member") + field + std::to_string(index); };
    auto memberIndex = [memberKey](ScriptObject* vector, int id) {
        const int count = vector->internals["__memberCount"].toInt();
        for (int i = 0; i < count; ++i)
            if (vector->internals[memberKey("Id", i)].toInt() == id) return i;
        return -1;
    };
    tsInstance->registerNative("ChannelVector::numMembers",
        [channelVector](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            return VMValue(vector ? vector->internals["__memberCount"].toInt() : 0);
        });
    tsInstance->registerNative("ChannelVector::getMemberId",
        [channelVector, memberKey](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            const int i = args.size() > 1 ? args[1].toInt() : -1;
            if (!vector || i < 0 || i >= vector->internals["__memberCount"].toInt()) return VMValue(0);
            return vector->internals[memberKey("Id", i)];
        });
    tsInstance->registerNative("ChannelVector::getMemberNick",
        [channelVector, memberKey](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            const int i = args.size() > 1 ? args[1].toInt() : -1;
            if (!vector || i < 0 || i >= vector->internals["__memberCount"].toInt()) return VMValue("");
            return vector->internals[memberKey("Nick", i)];
        });
    tsInstance->registerNative("ChannelVector::getFlags",
        [channelVector, memberKey](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            const int i = args.size() > 1 ? args[1].toInt() : -1;
            if (!vector || i < 0 || i >= vector->internals["__memberCount"].toInt()) return VMValue(0);
            return vector->internals[memberKey("Flags", i)];
        });
    // ChannelVector::SetMemberNick(i, nick): renames member i; false when i is
    // out of range.
    tsInstance->registerNative("ChannelVector::SetMemberNick",
        [channelVector, memberKey](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            const int i = args.size() > 1 ? args[1].toInt() : -1;
            if (!vector || i < 0 || i >= vector->internals["__memberCount"].toInt()) return VMValue(0);
            vector->internals[memberKey("Nick", i)] = args.size() > 2 ? args[2] : VMValue("");
            return VMValue(1);
        });
    tsInstance->registerNative("ChannelVector::findMember",
        [channelVector, memberIndex](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            if (!vector || args.size() < 2) return VMValue(-1);
            return VMValue(memberIndex(vector, args[1].toInt()));
        });
    tsInstance->registerNative("ChannelVector::addMember",
        [channelVector, memberKey, memberIndex](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            if (!vector || args.size() < 3) return VMValue(0);
            const int id = args[1].toInt();
            if (memberIndex(vector, id) >= 0) return VMValue(0);
            const int count = vector->internals["__memberCount"].toInt();
            vector->internals[memberKey("Id", count)] = VMValue(id);
            vector->internals[memberKey("Nick", count)] = args[2];
            vector->internals[memberKey("Flags", count)] = VMValue(args.size() > 3 ? args[3].toInt() : 0);
            vector->internals["__memberCount"] = VMValue(count + 1);
            return VMValue(1);
        });
    tsInstance->registerNative("ChannelVector::removeMember",
        [channelVector, memberKey, memberIndex](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            if (!vector || args.size() < 2) return VMValue(0);
            const int at = memberIndex(vector, args[1].toInt());
            if (at < 0) return VMValue(0);
            const int count = vector->internals["__memberCount"].toInt();
            for (int i = at + 1; i < count; ++i)
                for (const char* field : {"Id", "Nick", "Flags"})
                    vector->internals[memberKey(field, i - 1)] = vector->internals[memberKey(field, i)];
            for (const char* field : {"Id", "Nick", "Flags"})
                vector->internals.erase(memberKey(field, count - 1));
            vector->internals["__memberCount"] = VMValue(count - 1);
            return VMValue(1);
        });
    tsInstance->registerNative("ChannelVector::setFlags",
        [channelVector, memberKey](const auto& args) -> VMValue {
            auto* vector = channelVector(args);
            const int i = args.size() > 1 ? args[1].toInt() : -1;
            if (!vector || args.size() < 4 || i < 0 || i >= vector->internals["__memberCount"].toInt())
                return VMValue(0);
            const int flags = vector->internals[memberKey("Flags", i)].toInt();
            const int bits = args[2].toInt();
            vector->internals[memberKey("Flags", i)] = VMValue(args[3].toInt() ? (flags | bits) : (flags & ~bits));
            return VMValue(1);
        });
    tsInstance->registerNative("MessageVector::pushFrontLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue("");
            const int count = vector->internals["__lineCount"].toInt();
            for (int i = count; i > 0; --i) {
                vector->internals["__line" + std::to_string(i)] =
                    vector->internals["__line" + std::to_string(i - 1)];
                vector->internals["__lineTag" + std::to_string(i)] =
                    vector->internals["__lineTag" + std::to_string(i - 1)];
            }
            vector->internals["__line0"] = args[1];
            vector->internals["__lineTag0"] = args.size() > 2 ? args[2] : VMValue(0);
            vector->internals["__lineCount"] = VMValue(count + 1);
            refreshMessageVector(vector);
            return VMValue("");
        });
    tsInstance->registerNative("MessageVector::popBackLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.empty()) return VMValue(0);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue(0);
            const int count = vector->internals["__lineCount"].toInt();
            if (count <= 0) {
                Console::instance().printf(LogLevel::Error,"MessageVector::popBackLine: vector is empty");
                return VMValue(0);
            }
            vector->internals.erase("__line" + std::to_string(count - 1));
            vector->internals.erase("__lineTag" + std::to_string(count - 1));
            vector->internals["__lineCount"] = VMValue(count - 1);
            refreshMessageVector(vector);
            return VMValue(1);
        });
    tsInstance->registerNative("MessageVector::dump",
        [](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue("");
            std::string path;
            if (!TorchPath::safeOutputPath(".",args[1].toString().c_str(),path)) {
                Console::instance().printf(LogLevel::Error,"MessageVector::dump: invalid output path");
                return VMValue("");
            }
            Console::instance().printf(LogLevel::Info,"Dumping message vector %s to %s...",
                                       vector->name.c_str(),path.c_str());
            std::ofstream file(path,std::ios::binary|std::ios::trunc);
            if (!file) {
                Console::instance().printf(LogLevel::Error,"MessageVector::dump: could not open '%s'",path.c_str());
                return VMValue("");
            }
            if (args.size() > 2) file << args[2].toString() << '\n';
            const int count = vector->internals["__lineCount"].toInt();
            file << count << '\n';
            for (int i = 0; i < count; ++i) {
                const std::string message = vector->internals["__line" + std::to_string(i)].toString();
                std::string escaped;
                escaped.reserve(message.size()*2);
                for (unsigned char c : message) {
                    switch (c) {
                        case '"': escaped += "\\\""; break;
                        case '\\': escaped += "\\\\"; break;
                        case '\r': escaped += "\\r"; break;
                        case '\n': escaped += "\\n"; break;
                        case '\t': escaped += "\\t"; break;
                        case '\'': escaped += "\\'"; break;
                        default:
                            if ((c>=2&&c<=8)||(c>=11&&c<=12)||(c>=14&&c<=15)) {
                                static constexpr char remap[15]={0,0,0,'1','2','3','4','5','6',0,0,'7','8',0,'9'};
                                escaped += "\\c";
                                if (c==15) escaped += 'r';
                                else escaped += remap[c];
                            } else if (c<32) {
                                static constexpr char hex[]="0123456789ABCDEF";
                                escaped += "\\x";
                                escaped += hex[c>>4];
                                escaped += hex[c&0xf];
                            } else escaped += (char)c;
                            break;
                    }
                }
                file << vector->internals["__lineTag" + std::to_string(i)].toInt()
                     << ' ' << escaped << '\n';
            }
            return VMValue("");
        });
    tsInstance->registerNative("MessageVector::pushBackLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.size() < 2) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue("");
            const int count = vector->internals["__lineCount"].toInt();
            vector->internals["__line" + std::to_string(count)] = args[1];
            vector->internals["__lineTag" + std::to_string(count)] =
                args.size() > 2 ? args[2] : VMValue(0);
            vector->internals["__lineCount"] = VMValue(count + 1);
            refreshMessageVector(vector);
            return VMValue("");
        });
    tsInstance->registerNative("MessageVector::popFrontLine",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.empty()) return VMValue(0);
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue(0);
            const int count = vector->internals["__lineCount"].toInt();
            if (count <= 0) {
                Console::instance().printf(LogLevel::Error,"MessageVector::popFrontLine: vector is empty");
                return VMValue(0);
            }
            for (int i = 1; i < count; ++i) {
                vector->internals["__line" + std::to_string(i - 1)] =
                    vector->internals["__line" + std::to_string(i)];
                vector->internals["__lineTag" + std::to_string(i - 1)] =
                    vector->internals["__lineTag" + std::to_string(i)];
            }
            vector->internals.erase("__line" + std::to_string(count - 1));
            vector->internals.erase("__lineTag" + std::to_string(count - 1));
            vector->internals["__lineCount"] = VMValue(count - 1);
            refreshMessageVector(vector);
            return VMValue(1);
        });
    tsInstance->registerNative("MessageVector::clear",
        [refreshMessageVector](const auto& args) -> VMValue {
            if (args.empty()) return VMValue("");
            auto* vector = ScriptEngine::instance().findObject(args[0].toString().c_str());
            if (!vector) return VMValue("");
            vector->internals.clear();
            vector->internals["__lineCount"] = VMValue(0);
            refreshMessageVector(vector);
            return VMValue("");
        });
    tsInstance->registerNative("attach", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* vector = ScriptEngine::instance().findObject(args[1].toString().c_str());
        if (!vector || !EngineClasses::isA(vector->className, "MessageVector")) return VMValue(0);
        if (auto* ctl = getListCtrl(args[0].toString())) {
            ctl->fields["messageVector"] = args[1].toString();
            const int count=std::max(0,vector->internals["__lineCount"].toInt());
            ctl->text.clear();
            for (int i=0;i<count;++i) {
                if (i) ctl->text.push_back('\n');
                ctl->text+=vector->internals["__line"+std::to_string(i)].toString();
            }
            return VMValue(1);
        }
        return VMValue(0);
    });
    tsInstance->registerNative("GuiMessageVectorCtrl::detach", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString()))
            ctl->fields.erase("messageVector");
        return VMValue("");
    });
    // SDL's normal frame loop redraws continuously. Rebuilding the entire GUI
    // tree here made stock per-object loading callbacks do an O(controls)
    // refresh for every ghost during mission transfer.
    tsInstance->registerNative("repaint", [](const auto&) -> VMValue {
        return VMValue(1);
    });
    tsInstance->registerNative("getRowNumById", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl || args.size() < 2) return VMValue(-1);
        int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); i++)
            if (ctl->listRowIds[i] == id) return VMValue((int32_t)i);
        return VMValue(-1);
    });
    tsInstance->registerNative("setRowColor", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                int row = args[1].toInt();
                std::string color = args[2].toString();
                ctl->fields["rowColor" + std::to_string(row)] = color;
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setRowStyle", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                int row = args[1].toInt();
                if (row >= 0 && row < (int)ctl->listRows.size()) {
                    const std::string key = "rowStyle" + std::to_string(row);
                    const std::string style = args[2].toString();
                    auto existing = ctl->fields.find(key);
                    if (existing == ctl->fields.end() || existing->second != style)
                        ctl->fields[key] = style;
                }
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("addStyleSet", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const std::string prefix = "styleSet" + std::to_string(args[1].toInt());
        ctl->fields[prefix + ".fontType"] = args[2].toString();
        ctl->fields[prefix + ".fontSize"] = args[3].toString();
        if (args.size() > 4) ctl->fields[prefix + ".fontColor"] = args[4].toString();
        if (args.size() > 5) ctl->fields[prefix + ".fontColorHL"] = args[5].toString();
        if (args.size() > 6) ctl->fields[prefix + ".fontColorSEL"] = args[6].toString();
        return VMValue(1);
    });
    // ShellFancyArray::addStyle(id, font, size, color, colorHL, colorSEL):
    // the same style record a row selects with setRowStyle.
    tsInstance->registerNative("addStyle", [getListCtrl](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const auto* scriptObject = ctl->scriptObject();
        const std::string className = scriptObject ? scriptObject->className : ctl->className;
        if (EngineClasses::isA(className, "ShellFancyTextList")) {
            if (args.size() != 7) return VMValue(0);
            const int id = args[1].toInt();
            if (id == 0) return VMValue(0);
            const std::string stylePrefix = "styleSet" + std::to_string(id);
            if (ctl->fields.count(stylePrefix + ".fontType")) return VMValue(0);
        } else if (args.size() < 4) return VMValue(0);
        const std::string prefix = "styleSet" + std::to_string(args[1].toInt());
        ctl->fields[prefix + ".fontType"] = args[2].toString();
        ctl->fields[prefix + ".fontSize"] = args[3].toString();
        if (args.size() > 4) ctl->fields[prefix + ".fontColor"] = args[4].toString();
        if (args.size() > 5) ctl->fields[prefix + ".fontColorHL"] = args[5].toString();
        if (args.size() > 6) ctl->fields[prefix + ".fontColorSEL"] = args[6].toString();
        return VMValue(1);
    });
    tsInstance->registerNative("setRowStyleById", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i) {
            if (ctl->listRowIds[i] == id) {
                ctl->fields["rowStyle" + std::to_string(i)] = args[2].toString();
                return VMValue(1);
            }
        }
        return VMValue(0);
    });
    tsInstance->registerNative("setRowColorById", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i) {
            if (ctl->listRowIds[i] == id) {
                ctl->fields["rowColor" + std::to_string(i)] = args[2].toString();
                return VMValue(1);
            }
        }
        return VMValue(0);
    });
    tsInstance->registerNative("removeRow", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int row = args[1].toInt();
        if (row < 0 || row >= (int)ctl->listRows.size()) return VMValue(0);
        const int oldCount = (int)ctl->listRows.size();
        ctl->listRows.erase(ctl->listRows.begin() + row);
        if (row < (int)ctl->listRowIds.size()) ctl->listRowIds.erase(ctl->listRowIds.begin() + row);
        for (int i = row; i < oldCount - 1; ++i) {
            for (const char* prefix : {"rowColor", "rowStyle", "rowActive"}) {
                const std::string from = std::string(prefix) + std::to_string(i + 1);
                const std::string to = std::string(prefix) + std::to_string(i);
                auto value = ctl->fields.find(from);
                if (value == ctl->fields.end()) ctl->fields.erase(to);
                else ctl->fields[to] = value->second;
            }
        }
        ctl->fields.erase("rowColor" + std::to_string(oldCount - 1));
        ctl->fields.erase("rowStyle" + std::to_string(oldCount - 1));
        ctl->fields.erase("rowActive"+std::to_string(oldCount-1));
        const auto* scriptObject = ctl->scriptObject();
        const std::string className = scriptObject ? scriptObject->className : ctl->className;
        if (EngineClasses::isA(className, "GuiTextListCtrl") ||
            EngineClasses::isA(className, "ShellFancyTextList"))
            ctl->selectedRow = -1;
        else if (ctl->selectedRow == row) ctl->selectedRow = -1;
        else if (ctl->selectedRow > row) --ctl->selectedRow;
        updateListContentHeight(ctl);
        return VMValue(1);
    });
    tsInstance->registerNative("setText", [getListCtrl,scrollToControlTop](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->text = args[1].toString();
                if (ctl->className == "GuiMLTextCtrl") {
                    ctl->mlTagPositions.clear();
                    ctl->cursorPos = 0;
                    scrollToControlTop(ctl);
                }
                if (auto* obj = ctl->scriptObject())
                    obj->fields["text"] = VMValue(ctl->text);
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("cancelServerQuery", [](const auto&) -> VMValue {
        Engine::instance().network().stopServerQuery();
        return VMValue(1);
    });
    tsInstance->registerNative("addColumn", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        const bool fancyArray=ctl&&EngineClasses::isA(ctl->className,"ShellFancyArray");
        if (fancyArray&&(args.size()<6||args.size()>7)) return VMValue("");
        if (ctl && args.size() >= 3) {
            const int id = args[1].toInt();
            const std::string colName = args[2].toString();
            float colWidth = args.size() > 3 ? (float)args[3].toDouble() : 0.0f;
            float minWidth = args.size() > 4 ? (float)args[4].toDouble() : colWidth;
            float maxWidth = args.size() > 5 ? (float)args[5].toDouble() : colWidth;
            if (fancyArray) {
                minWidth = (float)std::max(2, args[4].toInt());
                maxWidth = (float)args[5].toInt();
                colWidth = (float)std::min((int)maxWidth,
                                           std::max((int)minWidth, args[3].toInt()));
            }
            const std::string format = args.size() > 6 ? args[6].toString() : "";
            ctl->listColumns.push_back({id, colName, colWidth, minWidth, maxWidth, format});
            ctl->sbColumns.push_back({colName, colWidth, true});
        }
        return VMValue(1);
    });
    // ShellFancyArray::clearColumns (LobbyPlayerList is a ShellFancyTextList):
    // the columns go; initColumns adds them
    // again (LobbyPlayerList).
    tsInstance->registerNative("clearColumns", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl) {
            ctl->listColumns.clear();
            ctl->sbColumns.clear();
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setSortColumn", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) {
            std::string colName = args[1].toString();
            // The stock browser passes the column's key; a plain name still works.
            for (size_t i = 0; i < ctl->sbColumns.size(); i++) {
                const bool keyed = i < ctl->listColumns.size() && !colName.empty() && colName.find_first_not_of("0123456789") == std::string::npos &&
                                   ctl->listColumns[i].id == std::atoi(colName.c_str());
                if (keyed || ctl->sbColumns[i].name == colName) { ctl->sbSortCol = (int)i; break; }
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setSortIncreasing", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (ctl && args.size() >= 2) ctl->sbSortInc = args[1].toBool();
        return VMValue(1);
    });
    tsInstance->registerNative("ShellFancyArray::setSortColumn", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue("");
        const int key = args[1].toInt();
        if (ctl->className == "GuiServerBrowser") {
            // The server browser keeps its own sort state: the stock script sets the remembered column here,
            // then its direction.
            for (size_t i = 0; i < ctl->listColumns.size() && i < ctl->sbColumns.size(); ++i)
                if (ctl->listColumns[i].id == key) { ctl->sbSortCol = (int)i; break; }
            return VMValue("");
        }
        const int current = ctl->fields.count("sortColumnKey")
            ? std::atoi(ctl->fields["sortColumnKey"].c_str()) : -1;
        bool increasing = !ctl->fields.count("sortIncreasing") || ctl->fields["sortIncreasing"] == "1";
        if (current == key) increasing = !increasing;
        ctl->fields["sortColumnKey"] = std::to_string(key);
        ctl->fields["sortIncreasing"] = increasing ? "1" : "0";
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::setSortIncreasing", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                ctl->fields["sortIncreasing"] = args[1].toBool() ? "1" : "0";
                if (ctl->className == "GuiServerBrowser") ctl->sbSortInc = args[1].toBool();
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::getSortColumnKey", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl ? (ctl->fields.count("sortColumnKey")
            ? std::atoi(ctl->fields["sortColumnKey"].c_str()) : -1) : -1);
    });
    tsInstance->registerNative("ShellFancyArray::getSortIncreasing", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(!ctl || !ctl->fields.count("sortIncreasing") || ctl->fields["sortIncreasing"] == "1");
    });
    tsInstance->registerNative("ShellFancyArray::setSecondarySortColumn", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString())) {
                const int key = args[1].toInt();
                const int primary = ctl->fields.count("sortColumnKey")
                    ? std::atoi(ctl->fields["sortColumnKey"].c_str()) : -1;
                const int secondary = ctl->fields.count("secondarySortColumnKey")
                    ? std::atoi(ctl->fields["secondarySortColumnKey"].c_str()) : -1;
                bool increasing = !ctl->fields.count("secondarySortIncreasing") ||
                    ctl->fields["secondarySortIncreasing"] == "1";
                if (secondary == key) increasing = !increasing;
                else ctl->fields["secondarySortColumnKey"] = std::to_string(key == primary ? -1 : key);
                ctl->fields["secondarySortIncreasing"] = increasing ? "1" : "0";
            }
        }
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::setSecondarySortIncreasing", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            if (auto* ctl = getListCtrl(args[0].toString()))
                ctl->fields["secondarySortIncreasing"] = args[1].toBool() ? "1" : "0";
        }
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::getSecondarySortColumnKey", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl && ctl->fields.count("secondarySortColumnKey")
            ? std::atoi(ctl->fields["secondarySortColumnKey"].c_str()) : -1);
    });
    tsInstance->registerNative("ShellFancyArray::getSecondarySortIncreasing", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(!ctl || !ctl->fields.count("secondarySortIncreasing") ||
                       ctl->fields["secondarySortIncreasing"] == "1");
    });
    tsInstance->registerNative("ShellFancyArray::getColumnWidth", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        const int index = args[1].toInt();
        return VMValue(ctl && index >= 0 && index < (int)ctl->listColumns.size()
            ? (int)ctl->listColumns[index].width : 0);
    });
    tsInstance->registerNative("ShellFancyArray::getSelectedRow", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        return VMValue(ctl ? ctl->selectedRow : -1);
    });
    tsInstance->registerNative("ShellFancyArray::setNumRows", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        if (auto* ctl = getListCtrl(args[0].toString())) {
            const int count = std::max(0, args[1].toInt());
            ctl->listRows.resize((size_t)count);
            ctl->listRowIds.resize((size_t)count, 0);
            if (ctl->selectedRow >= count) ctl->selectedRow = -1;
            const float configuredHeight=(float)std::atof(GuiShared::field(*ctl,"rowHeight","14").c_str());
            const float rowHeight=configuredHeight>0.0f?configuredHeight:14.0f;
            ctl->contentH=(float)count*rowHeight;
            updateListContentHeight(ctl);
        }
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::forceUpdate", [getListCtrl](const auto& args) -> VMValue {
        if (!args.empty()) getListCtrl(args[0].toString());
        return VMValue("");
    });
    tsInstance->registerNative("ShellFancyArray::scrollVisible", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = getListCtrl(args[0].toString());
        const int row = args[1].toInt();
        if (!ctl || row < 0 || row >= (int)ctl->listRows.size()) return VMValue("");
        const std::string rowHeightText = GuiShared::field(*ctl, "rowHeight");
        const float rowHeight = !rowHeightText.empty() && std::atof(rowHeightText.c_str()) > 0.0
            ? (float)std::atof(rowHeightText.c_str()) : 14.0f;
        GuiControl* scroll = ctl->parent;
        while (scroll && scroll->className != "GuiScrollCtrl") scroll = scroll->parent;
        if (scroll) {
            const float top = row * rowHeight;
            if (top < scroll->scrollY) scroll->scrollY = top;
            else if (top + rowHeight > scroll->scrollY + scroll->extentY)
                scroll->scrollY = top + rowHeight - scroll->extentY;
            const float maxScroll = std::max(0.0f, (float)ctl->listRows.size() * rowHeight - scroll->extentY);
            scroll->scrollY = std::clamp(scroll->scrollY, 0.0f, maxScroll);
        }
        return VMValue("");
    });

    tsInstance->registerNative("createFlagTossGauge", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().printf(LogLevel::Debug, "createFlagTossGauge: %s", args[0].toString().c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("setChatPage", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().setVariable("HUD::chatPage", args[0].toString().c_str());
        return VMValue(1);
    });

    // loadGui — look up and call the TS function (natives take priority over TS functions)
    tsInstance->registerNative("loadGui", [](const auto& args) -> VMValue {
        auto* ts = Engine::instance().script().ts();
        if (ts) {
            std::string guiName = args.empty() ? "" : args.back().toString();
            if (!guiName.empty()) {
                std::string execPath = "gui/" + guiName + ".gui";
                auto data = Engine::instance().fs().read(execPath.c_str());
                if (data.empty()) data = Engine::instance().fs().read(("base/" + execPath).c_str());
                if (!data.empty()) {
                    std::string src((const char*)data.data(), data.size());
                    ts->executeNested(src, execPath);
                }
            }
        }
        return VMValue(1);
    });

    tsInstance->registerNative("alxStopAll", [](const auto&) -> VMValue {
        auto& audio = Engine::instance().audio();
        audio.stopAll();
        std::set<SoundSource*> scriptSources;
        for (const auto& [name, source] : s_audioSources)
            if (audio.isSourceAlive(source)) scriptSources.insert(source);
        for (auto* source : scriptSources) audio.releaseSource(source);
        s_audioSources.clear();
        s_audioBuffers.clear();
        s_nextAudioHandle = 1;
        return VMValue(1);
    });
    tsInstance->registerNative("alxDestroySource", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string name = args[0].toString();
        auto it = s_audioSources.find(name);
        if (it == s_audioSources.end()) return VMValue(0);
        auto* source = it->second;
        auto& audio = Engine::instance().audio();
        for (auto alias = s_audioSources.begin(); alias != s_audioSources.end(); ) {
            if (alias->second == source) {
                s_audioBuffers.erase(alias->first);
                alias = s_audioSources.erase(alias);
            } else ++alias;
        }
        if (audio.isSourceAlive(source)) audio.releaseSource(source);
        return VMValue(1);
    });
    tsInstance->registerNative("alxPause", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto it = s_audioSources.find(args[0].toString());
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second)) return VMValue(0);
        it->second->pause();
        return VMValue(1);
    });
    tsInstance->registerNative("alxResume", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto it = s_audioSources.find(args[0].toString());
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second)) return VMValue(0);
        it->second->resume();
        return VMValue(1);
    });
    tsInstance->registerNative("alxListenerf", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const std::string param = args[0].toString();
        if (param == "AL_GAIN_LINEAR" || param == "AL_GAIN")
            Engine::instance().audio().setListenerGain((float)args[1].toDouble());
        return VMValue(1);
    });
    tsInstance->registerNative("alxListener3f", [](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue(0);
        const std::string param = args[0].toString();
        if (param == "AL_POSITION" || param == "AL_VELOCITY") {
            const Point3F value{args[1].toFloat(), args[2].toFloat(), args[3].toFloat()};
            if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
                return VMValue(0);
            if (param == "AL_POSITION") Engine::instance().audio().setListenerPosition(value);
            else Engine::instance().audio().setListenerVelocity(value);
        }
        return VMValue((param == "AL_POSITION" || param == "AL_VELOCITY") ? 1 : 0);
    });
    tsInstance->registerNative("alxListenerfv", [](const auto& args) -> VMValue {
        if (args.size() == 2) {
            float values[6]{};
            if (sscanf(args[1].toString().c_str(), "%f %f %f %f %f %f",
                       &values[0], &values[1], &values[2], &values[3], &values[4], &values[5]) != 6)
                return VMValue(0);
            const Point3F forward{values[0], values[1], values[2]};
            const Point3F up{values[3], values[4], values[5]};
            if (args[0].toString() != "AL_ORIENTATION") return VMValue(0);
            Engine::instance().audio().setListenerOrientation(forward, up);
            return VMValue(1);
        }
        if (args.size() != 7 || args[0].toString() != "AL_ORIENTATION") return VMValue(0);
        const Point3F forward{args[1].toFloat(), args[2].toFloat(), args[3].toFloat()};
        const Point3F up{args[4].toFloat(), args[5].toFloat(), args[6].toFloat()};
        if (!std::isfinite(forward.x) || !std::isfinite(forward.y) || !std::isfinite(forward.z) ||
            !std::isfinite(up.x) || !std::isfinite(up.y) || !std::isfinite(up.z)) return VMValue(0);
        Engine::instance().audio().setListenerOrientation(forward, up);
        return VMValue(1);
    });
    tsInstance->registerNative("alxEnableEnvironmental", [](const auto& args) -> VMValue {
        Engine::instance().audio().setEnvironmental(!args.empty() && args[0].toBool());
        return VMValue(1);
    });
    tsInstance->registerNative("alxEnvironmenti", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        return VMValue(Engine::instance().audio().setEnvironmenti(
            args[0].toString(), args[1].toInt()) ? 1 : 0);
    });
    tsInstance->registerNative("alxEnvironmentf", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        return VMValue(Engine::instance().audio().setEnvironmentf(
            args[0].toString(), args[1].toFloat()) ? 1 : 0);
    });
    tsInstance->registerNative("alxGetEnvironmenti", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        return VMValue(Engine::instance().audio().environmenti(args[0].toString()));
    });
    tsInstance->registerNative("alxGetEnvironmentf", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0.0f);
        return VMValue(Engine::instance().audio().environmentf(args[0].toString()));
    });
    // alx context queries feed the stock Settings→Audio provider dropdown.
    // The OpenAL Soft device names are the selectable providers on this port.
    static int s_audioProvider = 0;
    static int s_audioSpeaker = 0;
    tsInstance->registerNative("alxGetContexti", [](const auto& args) -> VMValue {
        std::string which = args.empty() ? "" : args[0].toString();
        if (which == "ALC_PROVIDER_COUNT")
            return VMValue(static_cast<int>(AudioSystem::outputDevices().size()));
        if (which == "ALC_SPEAKER_COUNT") return VMValue(1);
        if (which == "ALC_SPEAKER") return VMValue(s_audioSpeaker);
        if (which == "ALC_PROVIDER") {
            const auto devices = AudioSystem::outputDevices();
            const auto& selected = Engine::instance().audio().config().outputDevice;
            const auto found = std::find_if(devices.begin(), devices.end(), [&selected](const auto& d) {
                return d.name == selected;
            });
            return VMValue(found == devices.end() ? 0 : static_cast<int>(found - devices.begin()));
        }
        return VMValue(s_audioProvider);
    });
    tsInstance->registerNative("alxGetContextstr", [](const auto& args) -> VMValue {
        std::string which = args.empty() ? "" : args[0].toString();
        int idx = args.size() > 1 ? (int)args[1].toDouble() : 0;
        if (which == "ALC_PROVIDER_NAME") {
            const auto devices = AudioSystem::outputDevices();
            if (idx >= 0 && static_cast<size_t>(idx) < devices.size())
                return VMValue(devices[static_cast<size_t>(idx)].description);
            return VMValue("");
        }
        if (which == "ALC_SPEAKER_NAME") {
            if (idx <= 0) return VMValue("Generic Speakers");
            return VMValue("Generic Speakers %" + std::to_string(idx));
        }
        if (idx <= 0) return VMValue("Generic Software");
        return VMValue("Generic Software %" + std::to_string(idx));
    });
    tsInstance->registerNative("alxContexti", [](const auto& args) -> VMValue {
        // Setter: ALC_PROVIDER / ALC_SPEAKER / ALC_BUFFER_DYNAMIC_MEMORY_SIZE
        std::string which = args.empty() ? "" : args[0].toString();
        int val = args.size() > 1 ? (int)args[1].toDouble() : 0;
        if (which == "ALC_PROVIDER") {
            const auto devices = AudioSystem::outputDevices();
            if (val < 0 || static_cast<size_t>(val) >= devices.size()) return VMValue(0);
            const auto& selected = devices[static_cast<size_t>(val)].name;
            if (!Engine::instance().audio().setOutputDevice(selected)) return VMValue(0);
            if (auto* ts = Engine::instance().script().ts())
                ts->setGlobal("$pref::Audio::OutputDevice", VMValue(selected));
            s_audioProvider = val;
        }
        else if (which == "ALC_SPEAKER") s_audioSpeaker = val;
        return VMValue(1);
    });
    tsInstance->registerNative("torchSetAudioInputDevice", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const auto& device = args[0].toString();
        if (!Engine::instance().audio().setInputDevice(device)) return VMValue(0);
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal("$pref::Audio::InputDevice", VMValue(device));
        return VMValue(1);
    });
    tsInstance->registerNative("torchGetAudioInputDeviceCount", [](const auto&) -> VMValue {
        return VMValue(static_cast<int>(AudioSystem::inputDevices().size()));
    });
    tsInstance->registerNative("torchGetAudioInputDeviceName", [](const auto& args) -> VMValue {
        const int index = args.empty() ? -1 : args[0].toInt();
        const auto devices = AudioSystem::inputDevices();
        return index >= 0 && static_cast<size_t>(index) < devices.size()
            ? VMValue(devices[static_cast<size_t>(index)].description) : VMValue("");
    });
    tsInstance->registerNative("torchGetAudioInputDevice", [](const auto& args) -> VMValue {
        const int index = args.empty() ? -1 : args[0].toInt();
        const auto devices = AudioSystem::inputDevices();
        return index >= 0 && static_cast<size_t>(index) < devices.size()
            ? VMValue(devices[static_cast<size_t>(index)].name) : VMValue("");
    });
    tsInstance->registerNative("torchSetAudioOutputBoost", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& audio = Engine::instance().audio();
        audio.setOutputBoost(args[0].toFloat());
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal("$pref::Audio::OutputBoost", VMValue(audio.config().outputBoost));
        return VMValue(audio.config().outputBoost);
    });
    tsInstance->registerNative("torchSetMicrophoneGain", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& audio = Engine::instance().audio();
        audio.setMicrophoneGain(args[0].toFloat());
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal("$pref::Audio::MicrophoneGain", VMValue(audio.config().microphoneGain));
        return VMValue(audio.config().microphoneGain);
    });
    tsInstance->registerNative("torchSetMicrophoneGate", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& audio = Engine::instance().audio();
        audio.setMicrophoneGate(args[0].toFloat());
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal("$pref::Audio::MicrophoneGate", VMValue(audio.config().microphoneGate));
        return VMValue(audio.config().microphoneGate);
    });
    // Device pickers for the Options dialog. kind is "sinks" or "sources";
    // records are name<TAB>description, entry 0 is the system default.
    tsInstance->registerNative("torchAudioDevices", [](const auto& args) -> VMValue {
        const bool input = !args.empty() && args[0].toString() == "sources";
        std::string out;
        for (const auto& d : input ? AudioSystem::inputDevices() : AudioSystem::outputDevices()) {
            if (!out.empty()) out += "\n";
            out += d.name + "\t" + d.description;
        }
        return VMValue(out);
    });
    tsInstance->registerNative("torchAudioDevice", [](const auto& args) -> VMValue {
        const bool input = !args.empty() && args[0].toString() == "sources";
        const auto& cfg = Engine::instance().audio().config();
        return VMValue(input ? cfg.inputDevice : cfg.outputDevice);
    });
    tsInstance->registerNative("torchSetAudioDevice", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const bool input = args[0].toString() == "sources";
        const std::string name = args[1].toString();
        auto& audio = Engine::instance().audio();
        if (!(input ? audio.setInputDevice(name) : audio.setOutputDevice(name))) return VMValue(0);
        if (auto* ts = Engine::instance().script().ts())
            ts->setGlobal(input ? "$pref::Audio::InputDevice" : "$pref::Audio::OutputDevice", VMValue(name));
        return VMValue(1);
    });
    tsInstance->registerNative("torchAudioBoostMax", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().outputLimiterSupported() ? 2.0f : 1.0f);
    });
    tsInstance->registerNative("torchAudioControl", [](const auto& args) -> VMValue {
        const std::string w = args.empty() ? "" : args[0].toString();
        const auto& cfg = Engine::instance().audio().config();
        return VMValue(w == "boost" ? cfg.outputBoost : w == "gain" ? cfg.microphoneGain : cfg.microphoneGate);
    });
    tsInstance->registerNative("alxSetCaptureGainScale", [](const auto& args) -> VMValue {
        if (!args.empty())
            Engine::instance().audio().setCaptureGainScale(args[0].toFloat());
        return VMValue("");
    });
    tsInstance->registerNative("alxGetCaptureGainScale", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().captureGainScale());
    });
    tsInstance->registerNative("alxCaptureInit", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().initCapture() ? 1 : 0);
    });
    tsInstance->registerNative("alxCaptureDestroy", [](const auto&) -> VMValue {
        Engine::instance().game().stopVoiceCapture();
        Engine::instance().audio().destroyCapture();
        return VMValue("");
    });
    tsInstance->registerNative("alxCaptureStart", [](const auto& args) -> VMValue {
        const bool local = !args.empty() && args[0].toBool();
        return VMValue(Engine::instance().game().startVoiceCapture(local) ? 1 : 0);
    });
    tsInstance->registerNative("alxCaptureStop", [](const auto&) -> VMValue {
        Engine::instance().game().stopVoiceCapture();
        return VMValue("");
    });
    tsInstance->registerNative("alxIsCapturing", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().isCapturing() ? 1 : 0);
    });
    // audio.cc: forced outer falloffs and the inner falloff scale.
    tsInstance->registerNative("alxDisableOuterFalloffs", [](const auto& args) -> VMValue {
        const std::string value = args.empty() ? std::string() : args[0].toString();
        // dAtob: "true" or a non-zero number.
        Engine::instance().audio().disableOuterFalloffs(strcasecmp(value.c_str(), "true") == 0 ||
                                                        std::atof(value.c_str()) != 0.0);
        return VMValue("");
    });
    tsInstance->registerNative("alxSetInnerFalloffScale", [](const auto& args) -> VMValue {
        Engine::instance().audio().setInnerFalloffScale(args.empty() ? 1.0f : args[0].toFloat());
        return VMValue("");
    });
    tsInstance->registerNative("alxGetInnerFalloffScale", [](const auto&) -> VMValue {
        return VMValue(AudioSystem::innerFalloffScale());
    });
    // alxSetChannelVolume(channel, volume) / alxGetChannelVolume(channel):
    // the channel is an Audio::AudioTypes value ($MusicAudioType...).
    tsInstance->registerNative("alxSetChannelVolume", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const int type = std::atoi(args[0].toString().c_str());
        if (!Engine::instance().audio().setChannelVolume(type, (float)std::atof(args[1].toString().c_str())))
            Console::instance().printf(LogLevel::Error, "cAudio_alxSetChannelVolume: invalid channel '%d'", type);
        return VMValue("");
    });
    tsInstance->registerNative("alxGetChannelVolume", [](const auto& args) -> VMValue {
        const int type = args.empty() ? 0 : std::atoi(args[0].toString().c_str());
        if (type < 0 || type >= AudioSystem::NumAudioTypes) {
            Console::instance().printf(LogLevel::Error, "cAudio_alxGetChannelVolume: invalid channel '%d'", type);
            return VMValue(0.0f);
        }
        return VMValue(Engine::instance().audio().channelVolume(type));
    });
    // alxPlayMusic(file): the shipped client streams the file (a game
    // directory path, "base\\music\\lush.mp3"); finishedMusicStream(stopped)
    // follows its end or a stop.
    tsInstance->registerNative("alxPlayMusic", [this](const auto& args) -> VMValue {
        std::string path = args.empty() ? std::string() : args[0].toString();
        for (char& c : path) if (c == '\\') c = '/';
        auto& audio = Engine::instance().audio();
        audio.onMusicFinished = [this](bool stopped) {
            if (tsInstance) tsInstance->callFunction("finishedMusicStream", {VMValue(stopped ? "true" : "false")});
        };
        audio.playMusic(path);
        return VMValue("");
    });
    tsInstance->registerNative("alxStopMusic", [](const auto&) -> VMValue {
        Engine::instance().audio().stopMusic();
        return VMValue("");
    });
    tsInstance->registerNative("alxCreateSource", [audioProfilePath, audioProfileSettings](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string name = args[0].toString();
        std::string soundName = args[1].toString();
        const std::string profileName = soundName;
        const std::string profilePath = audioProfilePath(soundName);
        if (!profilePath.empty()) soundName = profilePath;
        auto& audio = Engine::instance().audio();
        SoundBuffer* buf = nullptr;
        auto tryLoad = [&](const std::string& path) {
            buf = audio.loadSound(path.c_str());
            return buf != nullptr;
        };
        std::string path = "sound/" + soundName + ".wav";
        if (!tryLoad(path)) { path = "sound/" + soundName + ".ogg"; tryLoad(path); }
        // Full relative paths (e.g. "voice/Male1/gbl.hi.wav" from voice.vl2)
        if (!buf && soundName.find('/') != std::string::npos) {
            tryLoad(soundName);
            if (!buf) {
                std::string lower = soundName;
                for (auto& c : lower) c = (char)tolower((unsigned char)c);
                tryLoad(lower);
            }
            // voice.vl2 keeps its packs under audio/ ("voice/Male1/gbl.hi.wav"
            // is audio/voice/Male1/gbl.hi.wav).
            if (!buf) tryLoad("audio/" + soundName);
            if (buf) path = soundName;
        }
        if (!buf) {
            for (auto& c : soundName) c = (char)tolower((unsigned char)c);
            path = "sound/" + soundName + ".wav";
            if (!tryLoad(path)) { path = "sound/" + soundName + ".ogg"; tryLoad(path); }
        }
        if (!buf) return VMValue(0);
        SoundSource* src = audio.createSource(true);
        if (!src) return VMValue(0);
        // alxCreateSource allocates a stopped, reusable source.
        audioProfileSettings(profileName, *src);
        auto old = s_audioSources.find(name);
        if (old != s_audioSources.end()) {
            SoundSource* oldSource = old->second;
            for (auto alias = s_audioSources.begin(); alias != s_audioSources.end(); ) {
                if (alias->second == oldSource) {
                    s_audioBuffers.erase(alias->first);
                    alias = s_audioSources.erase(alias);
                } else {
                    ++alias;
                }
            }
            if (audio.isSourceAlive(oldSource)) audio.releaseSource(oldSource);
        }
        s_audioSources[name] = src;
        s_audioBuffers[name] = buf;
        // Numeric handle so script-side alxPlay(%handle) can resolve the source
        int h = s_nextAudioHandle++;
        s_audioSources[std::to_string(h)] = src;
        s_audioBuffers[std::to_string(h)] = buf;
        return VMValue((double)h);
    });
    tsInstance->registerNative("alxGetWaveLen", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        auto it = s_audioSources.find(name);
        if (it != s_audioSources.end()) {
            if (!Engine::instance().audio().isSourceAlive(it->second)) {
                s_audioSources.erase(it);
                s_audioBuffers.erase(name);
                it = s_audioSources.end();
            }
        }
        if (it != s_audioSources.end()) {
            auto buffer = s_audioBuffers.find(name);
            if (buffer != s_audioBuffers.end()) return VMValue((int)buffer->second->durationMs);
        }
        auto& audio = Engine::instance().audio();
        SoundBuffer* buffer = audio.loadSound(name.c_str());
        if (!buffer && name.rfind("audio/", 0) != 0)
            buffer = audio.loadSound(("audio/" + name).c_str());
        return buffer ? VMValue((int)buffer->durationMs) : VMValue(0);
    });
    tsInstance->registerNative("alxSourcef", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(1);
        std::string name = args[0].toString();
        std::string param = args[1].toString();
        float val = (float)args[2].toDouble();
        auto it = s_audioSources.find(name);
        if (it == s_audioSources.end()) return VMValue(1);
        if (!Engine::instance().audio().isSourceAlive(it->second)) {
            s_audioSources.erase(it);
            s_audioBuffers.erase(name);
            return VMValue(0);
        }
        auto* src = it->second;
        if (param == "volume" || param == "AL_GAIN") src->setVolume(val);
        else if (param == "pitch" || param == "AL_PITCH") src->setPitch(val);
        else if (param == "looping" || param == "AL_LOOPING") src->setLooping(val != 0);
        else if (param == "AL_REFERENCE_DISTANCE" || param == "minDistance")
            src->setDistance(val, src->maxDistance);
        else if (param == "AL_MAX_DISTANCE" || param == "maxDistance")
            src->setDistance(src->referenceDistance, val);
        else if (param == "rolloff" || param == "rolloffFactor" || param == "AL_ROLLOFF_FACTOR")
            src->setRolloff(val);
        else if (param == "offset" || param == "AL_SEC_OFFSET") {
            const auto buffer = s_audioBuffers.find(name);
            const uint32_t duration = buffer == s_audioBuffers.end()
                ? 0 : buffer->second->durationMs;
            src->setOffsetSeconds(SoundSource::clampOffsetSeconds(val, duration));
        }
        return VMValue(1);
    });
    tsInstance->registerNative("alxSource3f", [](const auto& args) -> VMValue {
        if (args.size() < 5) return VMValue(0);
        const std::string name = args[0].toString();
        auto it = s_audioSources.find(name);
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second))
            return VMValue(0);
        const Point3F value{args[2].toFloat(), args[3].toFloat(), args[4].toFloat()};
        if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
            return VMValue(0);
        if (args[1].toString() == "AL_POSITION") it->second->setPosition(value);
        else if (args[1].toString() == "AL_VELOCITY") it->second->setVelocity(value);
        return VMValue(1);
    });
    tsInstance->registerNative("alxSourcei", [](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto it = s_audioSources.find(args[0].toString());
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second))
            return VMValue(0);
        const std::string param = args[1].toString();
        if (param == "AL_LOOPING") it->second->setLooping(args[2].toBool());
        else if (param == "AL_SOURCE_RELATIVE") it->second->setRelative(args[2].toBool());
        else return VMValue(0);
        return VMValue(1);
    });
    // audio.cc alxGetSource* / alxGetListener*: the values the alx setters
    // keep; an unknown enum warns and answers 0 as retail does.
    auto liveSource = [](const std::string& handle) -> SoundSource* {
        auto it = s_audioSources.find(handle);
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second)) return nullptr;
        return it->second;
    };
    auto triple = [](const Point3F& v) {
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g", v.x, v.y, v.z);
        return VMValue(buffer);
    };
    tsInstance->registerNative("alxGetSourcef", [liveSource](const auto& args) -> VMValue {
        const std::string param = args.size() > 1 ? args[1].toString() : "";
        SoundSource* src = liveSource(args.empty() ? "" : args[0].toString());
        float value = 0.0f;
        if (param == "AL_GAIN" || param == "AL_GAIN_LINEAR") value = src ? src->volume : 0.0f;
        else if (param == "AL_PITCH") value = src ? src->pitch : 0.0f;
        else if (param == "AL_REFERENCE_DISTANCE") value = src ? src->referenceDistance : 0.0f;
        else if (param == "AL_MAX_DISTANCE") value = src ? src->maxDistance : 0.0f;
        else if (param == "AL_ROLLOFF_FACTOR") value = src ? src->rolloffFactor : 0.0f;
        else if (param == "AL_SEC_OFFSET") value = src ? src->offsetSeconds : 0.0f;
        else {
            Console::instance().printf(LogLevel::Warn, "cAudio_alxGetSourcef: invalid enum name '%s'", param.c_str());
            return VMValue(0.0f);
        }
        return VMValue(value);
    });
    tsInstance->registerNative("alxGetSource3f", [liveSource, triple](const auto& args) -> VMValue {
        const std::string param = args.size() > 1 ? args[1].toString() : "";
        SoundSource* src = liveSource(args.empty() ? "" : args[0].toString());
        if (param == "AL_POSITION") return src ? triple(src->position) : VMValue("0 0 0");
        if (param == "AL_VELOCITY") return src ? triple(src->velocity) : VMValue("0 0 0");
        Console::instance().printf(LogLevel::Warn, "cAudio_alxGetSource3f: invalid enum name '%s'", param.c_str());
        return VMValue("0 0 0");
    });
    tsInstance->registerNative("alxGetSourcei", [liveSource](const auto& args) -> VMValue {
        const std::string param = args.size() > 1 ? args[1].toString() : "";
        SoundSource* src = liveSource(args.empty() ? "" : args[0].toString());
        if (param == "AL_LOOPING") return VMValue(src && src->looping ? 1 : 0);
        if (param == "AL_SOURCE_RELATIVE") return VMValue(src && src->relative ? 1 : 0);
        if (param == "AL_SOURCE_STATE") return VMValue(src && src->isPlaying() ? 0x1012 : 0x1014);
        Console::instance().printf(LogLevel::Warn, "cAudio_alxGetSourcei: invalid enum name '%s'", param.c_str());
        return VMValue(0);
    });
    tsInstance->registerNative("alxGetListenerf", [](const auto& args) -> VMValue {
        const std::string param = args.empty() ? "" : args[0].toString();
        if (param == "AL_GAIN" || param == "AL_GAIN_LINEAR") return VMValue(Engine::instance().audio().listenerGain());
        Console::instance().printf(LogLevel::Warn, "cAudio_alxGetListenerf: invalid enum name '%s'", param.c_str());
        return VMValue(0.0f);
    });
    tsInstance->registerNative("alxGetListener3f", [triple](const auto& args) -> VMValue {
        const std::string param = args.empty() ? "" : args[0].toString();
        if (param == "AL_POSITION") return triple(Engine::instance().audio().listenerPosition());
        if (param == "AL_VELOCITY") return triple(Engine::instance().audio().listenerVelocity());
        Console::instance().printf(LogLevel::Warn, "cAudio_alxGetListener3f: invalid enum name '%s'", param.c_str());
        return VMValue("0 0 0");
    });
    tsInstance->registerNative("alxGetListeneri", [](const auto& args) -> VMValue {
        Console::instance().printf(LogLevel::Warn, "cAudio_alxGetListeneri: invalid enum name '%s'",
                                   args.empty() ? "" : args[0].toString().c_str());
        return VMValue(0);
    });
    // alxSetEnvironment(AudioEnvironment): its fields become the listener's
    // environment, as alxEnvironmenti/f set them one at a time.
    tsInstance->registerNative("alxSetEnvironment", [](const auto& args) -> VMValue {
        auto& audio = Engine::instance().audio();
        ScriptObject* env = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (!env || strcasecmp(env->className.c_str(), "AudioEnvironment") != 0) {
            audio.setEnvironmental(false);
            return VMValue("");
        }
        audio.setEnvironmental(true);
        for (const auto& [field, value] : env->fields) {
            const std::string text = value.toString();
            if (text.find('.') == std::string::npos) audio.setEnvironmenti(field, value.toInt());
            else audio.setEnvironmentf(field, value.toFloat());
        }
        return VMValue("");
    });
    tsInstance->registerNative("alxForceMaxDistanceUpdate", [](const auto& args) -> VMValue {
        Console::instance().setVariable("Torch::forceMaxDistanceUpdate",
                                        !args.empty() && args[0].toBool() ? "1" : "0");
        return VMValue("");
    });
    tsInstance->registerNative("AudioDestroy", [](const auto&) -> VMValue {
        auto& audio = Engine::instance().audio();
        if (audio.isInitialized()) {
            for (auto& [handle, source] : s_audioSources)
                if (audio.isSourceAlive(source)) audio.releaseSource(source);
            s_audioSources.clear();
            s_audioBuffers.clear();
            audio.stopAll();
            audio.shutdown();
        }
        return VMValue("");
    });
    tsInstance->registerNative("getAudioDriverList", [](const auto&) -> VMValue {
        std::string list;
        for (const auto& device : AudioSystem::outputDevices())
            list += (list.empty() ? "" : "\t") + device.description;
        return VMValue(list);
    });
    tsInstance->registerNative("getAudioDriverInfo", [](const auto&) -> VMValue {
        if (!Engine::instance().audio().isInitialized()) return VMValue("");
        return VMValue(Engine::instance().audio().driverInfo());
    });
    tsInstance->registerNative("alxSource3i", [](const auto& args) -> VMValue {
        if (args.size() < 5) return VMValue(0);
        auto it = s_audioSources.find(args[0].toString());
        if (it == s_audioSources.end() || !Engine::instance().audio().isSourceAlive(it->second)) return VMValue(0);
        if (args[1].toString() != "AL_AUXILIARY_SEND_FILTER") return VMValue(0);
        const int send = args[3].toInt();
        const int filter = args[4].toInt();
        if (send < 0 || filter < 0) return VMValue(0);
        it->second->setAuxiliarySend((uint32_t)args[2].toInt(), send, (uint32_t)filter);
        return VMValue(1);
    });
    tsInstance->registerNative("alxStop", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(1);
        std::string name = args[0].toString();
        auto it = s_audioSources.find(name);
        if (it != s_audioSources.end()) {
            if (Engine::instance().audio().isSourceAlive(it->second)) it->second->stop();
            else { s_audioSources.erase(it); s_audioBuffers.erase(name); }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("playAudio", [audioProfilePath](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        const std::string object = args[0].toString();
        const std::string channel = args[1].toString();
        std::string path = audioProfilePath(args[2].toString());
        if (path.empty()) return VMValue(0);
        auto& audio = Engine::instance().audio();
        auto* buffer = audio.loadSound(path.c_str());
        if (!buffer) return VMValue(0);
        const std::string key = object + ":" + channel;
        auto old = s_audioSources.find(key);
        if (old != s_audioSources.end() && audio.isSourceAlive(old->second)) {
            old->second->stop();
            audio.releaseSource(old->second);
            s_audioSources.erase(old);
            s_audioBuffers.erase(key);
        }
        auto* source = audio.createSource(true);
        if (!source) return VMValue(0);
        source->play(buffer);
        s_audioSources[key] = source;
        s_audioBuffers[key] = buffer;
        return VMValue(1);
    });
    tsInstance->registerNative("stopAudio", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const std::string prefix = args[0].toString() + ":" + args[1].toString();
        auto it = s_audioSources.find(prefix);
        if (it == s_audioSources.end()) return VMValue(1);
        if (Engine::instance().audio().isSourceAlive(it->second)) {
            it->second->stop();
            Engine::instance().audio().releaseSource(it->second);
        }
        s_audioSources.erase(it);
        s_audioBuffers.erase(prefix);
        return VMValue(1);
    });

    tsInstance->registerNative("alxEnableForceFeedback", [](const auto&) -> VMValue {
        return VMValue(1);
    });
    tsInstance->registerNative("setTimeScale", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        Engine::instance().game().setTimeScale(args[0].toFloat());
        return VMValue(1);
    });
    tsInstance->registerNative("setSensorGroupCount", [](const auto& args) -> VMValue {
        if (args.empty() || args[0].toInt() < 0 || args[0].toInt() > 32) return VMValue(0);
        Engine::instance().game().setSensorGroupCount(args[0].toInt());
        return VMValue(1);
    });
    tsInstance->registerNative("setSensorGroupListenMask", [](const auto& args) -> VMValue {
        if (args.size() < 2 || args[0].toInt() < 0 || args[0].toInt() >= 32) return VMValue(0);
        char* end = nullptr;
        const std::string text = args[1].toString();
        const unsigned long mask = std::strtoul(text.c_str(), &end, 0);
        if (!end || *end != '\0' || mask > 0xfffffffful) return VMValue(0);
        Engine::instance().game().setSensorGroupListenMask(args[0].toInt(),
                                                            (uint32_t)mask);
        return VMValue(1);
    });
    tsInstance->registerNative("setSensorGroupFriendlyMask", [](const auto& args) -> VMValue {
        if (args.size() < 2 || args[0].toInt() < 0 || args[0].toInt() >= 32) return VMValue(0);
        char* end = nullptr;
        const std::string text = args[1].toString();
        const unsigned long mask = std::strtoul(text.c_str(), &end, 0);
        if (!end || *end != '\0' || mask > 0xfffffffful) return VMValue(0);
        Engine::instance().game().setSensorGroupFriendlyMask(args[0].toInt(),
                                                              (uint32_t)mask);
        return VMValue(1);
    });
    tsInstance->registerNative("setTargetFriendlyMask", [](const auto& args) -> VMValue {
        if (args.size() < 2 || args[0].toInt() < 0 || args[0].toInt() >= 32) return VMValue(0);
        char* end = nullptr;
        const std::string text = args[1].toString();
        const unsigned long mask = std::strtoul(text.c_str(), &end, 0);
        if (!end || *end != '\0' || mask > 0xfffffffful) return VMValue(0);
        Engine::instance().game().setTargetFriendlyMask(args[0].toInt(),
                                                         (uint32_t)mask);
        return VMValue(1);
    });
    tsInstance->registerNative("setSensorGroupColor", [](const auto& args) -> VMValue {
        if (args.size() < 3 || args[0].toInt() < 0 || args[0].toInt() >= 32) return VMValue(0);
        std::istringstream color(args[2].toString());
        ColorF value{};
        if (!(color >> value.r >> value.g >> value.b >> value.a)) return VMValue(0);
        if (value.a > 1.0f) {
            value.r /= 255.0f; value.g /= 255.0f;
            value.b /= 255.0f; value.a /= 255.0f;
        }
        Engine::instance().game().setSensorGroupColor(args[0].toInt(),
                                                       (uint32_t)args[1].toInt(), value);
        return VMValue(1);
    });
    // WON client natives (login, account, auth info, IRC server list): src/won.
    won::registerWonNatives(*tsInstance);

    // Journal stubs — journal files store demo/input replay data
    tsInstance->registerNative("loadJournal", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().printf(LogLevel::Info, "loadJournal: %s", args[0].toString().c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("saveJournal", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().printf(LogLevel::Info, "saveJournal: %s", args[0].toString().c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("playJournal", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().printf(LogLevel::Info, "playJournal: %s", args[0].toString().c_str());
        return VMValue(1);
    });

    // Recordings screen queries. .rec header layout (see demo.cpp):
    //   U8 strlen + "Tribes2 Recording" + U32 protocol + U32 lengthMs + U32 ibSize
    tsInstance->registerNative("getDemoVersion", [](const auto&) -> VMValue {
        // What startRecord can actually emit, not the selected playback/DSO metadata.
        return VMValue(V12::supportsNativeRecordingTarget()
            ? static_cast<int32_t>(V12::NativeRecordingTag) : -1);
    });
    tsInstance->registerNative("isDemoPlaybackVersion", [](const auto& args) -> VMValue {
        return VMValue(!args.empty() && T2Demo::isPlaybackTag(
            static_cast<uint32_t>(args[0].toInt()), T2Version::demoTag()));
    });
    tsInstance->registerNative("getDemoVersionLength", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("-1\t-1");
        auto data = Engine::instance().fs().read(args[0].toString().c_str());
        static const char* sig = "Tribes2 Recording";
        if (data.size() < 26 || data[0] != (uint8_t)strlen(sig) ||
            std::string((const char*)data.data() + 1, strlen(sig)) != sig)
            return VMValue("-1\t-1");
        auto u32 = [&](size_t off) -> uint32_t {
            return (uint32_t)data[off] | ((uint32_t)data[off + 1] << 8) |
                   ((uint32_t)data[off + 2] << 16) | ((uint32_t)data[off + 3] << 24);
        };
        size_t p = 1 + strlen(sig);
        return VMValue(std::to_string(u32(p)) + "\t" + std::to_string(u32(p + 4)));
    });

    // EffectProfile is called by audio scripts
    tsInstance->registerNative("EffectProfile", [](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            std::string name = args[0].toString();
            std::string props = args[1].toString();
            Console::instance().printf(LogLevel::Debug, "EffectProfile: %s = %s", name.c_str(), props.c_str());
            Console::instance().setVariable(("SFX::" + name).c_str(), props.c_str());
        }
        return VMValue(1);
    });

    // addMaterialMapping is called by material scripts
    tsInstance->registerNative("addMaterialMapping", [](const auto& args) -> VMValue {
        std::vector<std::string> values;
        for (const auto& arg : args) values.push_back(arg.toString());
        MaterialPropertyMap::instance().addMapping(values);
        return VMValue(1);
    });

    // Networking: route commands through the game's connection
    tsInstance->registerNative("commandToClient", [](const auto& args) -> VMValue {
        // commandToClient(client, funcName, arg1, arg2, ...)
        if (args.size() < 2) return VMValue(0);
        std::string func = args[1].toString();
        std::vector<std::string> callbackArgs;
        for (size_t i = 2; i < args.size(); i++) callbackArgs.push_back(args[i].toString());
        Console::instance().printf(LogLevel::Debug, "commandToClient: %s (%zu args)",
                                   func.c_str(), callbackArgs.size());
        // Send over wire if connected (server to client)
        auto* conn = Engine::instance().game().activeConnection();
        if (conn && conn->isConnected()) {
            conn->sendRemoteCommand(func, callbackArgs);
        } else {
            // Local fallback: execute directly
            auto* ts = Engine::instance().script().ts();
            if (ts && ts->hasFunction(func)) {
                std::vector<VMValue> callbackArgs;
                for (size_t i = 2; i < args.size(); ++i)
                    callbackArgs.push_back(args[i]);
                ts->callFunction(func, callbackArgs);
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("commandToServer", [](const auto& args) -> VMValue {
        // commandToServer(funcName, arg1, arg2, ...)
        if (args.empty()) return VMValue(0);
        // game/net.cc: a RemoteCommandEvent on the ServerConnection.
        if (auto* server = EngineObjects::get<GameConnection>("ServerConnection"); server && !server->isServer) {
            std::vector<std::string> argv;
            const std::string command = args[0].toString();
            argv.push_back(NetStrings::isTag(command) ? command : NetStrings::literal(command));
            for (size_t i = 1; i < args.size(); ++i) argv.push_back(args[i].toString());
            server->sendRemoteCommand(argv);
            return VMValue("");
        }
        std::string func = args[0].toString();
        std::vector<std::string> callbackArgs;
        for (size_t i = 1; i < args.size(); i++) callbackArgs.push_back(args[i].toString());
        std::string cmd = func;
        for (size_t i = 1; i < args.size(); i++)
            cmd += " " + args[i].toString();
        Console::instance().printf(LogLevel::Debug, "commandToServer: %s", cmd.c_str());
        // Send over wire if connected (client to server)
        auto* conn = Engine::instance().game().activeConnection();
        if (conn && conn->isConnected()) {
            conn->sendRemoteCommand(func, callbackArgs);
        } else {
            // Local commands do not need to be reparsed as TorqueScript source.
            // In particular, `cycleWeapon next` is console command syntax, not
            // a valid TorqueScript function call.
            // With no server, a command goes nowhere (net.cc returns when
            // there is no connection to the server).
            if (auto* item = Console::instance().find(func.c_str()); item && item->cmd) {
                std::vector<std::string> words{func};
                for (size_t i = 1; i < args.size(); i++) words.push_back(args[i].toString());
                std::vector<const char*> argv;
                for (auto& word : words) argv.push_back(word.c_str());
                item->cmd((int32_t)argv.size(), argv.data());
            }
        }
        return VMValue(1);
    });

    // Server browser networking
    tsInstance->registerNative("queryLanServers", [](const auto& args) -> VMValue {
        auto& net = Engine::instance().network();
        net.queryLanServers();
        return VMValue(1);
    });
    tsInstance->registerNative("stopServerQuery", [](const auto&) -> VMValue {
        Engine::instance().network().stopServerQuery();
        return VMValue(1);
    });
    tsInstance->registerNative("getLiveMissionCRC", [](const auto&) -> VMValue {
        return VMValue((int32_t)Engine::instance().game().getLiveMissionCrc());
    });
    tsInstance->registerNative("getLiveTargetInfo", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const int targetId = std::clamp(args[0].toInt(), 0, 0x1ff);
        const auto* target = Engine::instance().game().getLiveTarget(
            (uint16_t)targetId);
        if (!target) return VMValue("");
        return VMValue(target->name + "\t" + target->skin + "\t" + target->type);
    });
    tsInstance->registerNative("queryMasterServer", [](const auto& args) -> VMValue {
        // With the WON emulator on, the list comes from its master over the Torque protocol.
        if (won::WonRuntime::instance().enabled()) {
            auto text = [&](size_t i) { return i < args.size() ? args[i].toString() : std::string(); };
            auto num = [&](size_t i, uint32_t fallback) {
                return i < args.size() && !args[i].toString().empty() ? (uint32_t)std::strtoul(args[i].toString().c_str(), nullptr, 10) : fallback;
            };
            won::ListQuery q;
            q.flags = num(1, 0);
            q.gameType = text(2);
            q.missionType = text(3);
            q.minPlayers = num(4, 0);
            q.maxPlayers = num(5, 255);
            q.maxBots = num(6, 16);
            q.regions = num(7, 0xffffffffu);
            q.minCpu = num(9, 0);
            q.infoFlags = num(10, 0);
            q.version = T2Version::build();  // what the 0x80 "current version" flag matches
            std::string body;
            for (const won::ServerAddress& a : won::WonRuntime::instance().masterList(q)) body += a.toString() + "\n";
            Engine::instance().network().setMeshServerOwners(
                won::WonRuntime::instance().meshServerOwners());
            Console::instance().setVariable("serverQuerySource", "master");
            Console::instance().printf(LogLevel::Info, "queryMasterServer (WON): %zu servers", (size_t)std::count(body.begin(), body.end(), '\n'));
            Engine::instance().network().queryMasterResults(body, (q.infoFlags & 0x80) != 0);
            return VMValue(1);
        }
        std::string masterUrl = args.empty() ? "" : args[0].toString();
        bool numericLegacyPort = !masterUrl.empty();
        for (unsigned char c : masterUrl)
            if (c < '0' || c > '9') { numericLegacyPort = false; break; }
        if (numericLegacyPort) masterUrl.clear();
        if (!masterUrl.empty()) {
            Console::instance().printf(LogLevel::Info, "queryMasterServer: %s", masterUrl.c_str());
            Engine::instance().network().queryMasterServer(masterUrl.c_str());
        } else {
            const char* envMaster = getenv("TORCH_MASTER_SERVER");
            const std::string selected = selectMasterServerUrl(
                Engine::instance().demoMode,
                "",
                Console::instance().getStringVariable("demoMasterServer", ""),
                envMaster ? envMaster : "");
            if (selected.empty() && Engine::instance().demoMode)
                Console::instance().printf(LogLevel::Warn,
                    "Demo master server is empty; falling back to LAN discovery");
            Engine::instance().network().queryMasterServer(selected.c_str());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("addRow", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        std::string cname = args.empty() ? "" : args[0].toString();
        auto* ctl = getListCtrl(cname);
        ScriptObject* object = args.empty() ? nullptr : ScriptEngine::instance().findObject(cname.c_str());
        if (ctl && args.size() == 1 && object &&
            EngineClasses::isA(object->className, "ShellFancyArray") &&
            !EngineClasses::isA(object->className, "ShellFancyTextList")) {
            const int row = (int)ctl->listRows.size();
            ctl->listRows.emplace_back();
            ctl->listRowIds.push_back(row);
            const float rowHeight = std::max(1.0f, (float)std::atof(
                GuiShared::field(*ctl, "rowHeight", "14").c_str()));
            ctl->extentY = std::max(ctl->extentY, (float)ctl->listRows.size() * rowHeight);
            updateListContentHeight(ctl);
            return VMValue("");
        }
        if (ctl && args.size() >= 3) {
            const int oldCount = (int)ctl->listRows.size();
            int id = args[1].toInt();
            std::string txt = args[2].toString();
            size_t insertAt = ctl->listRows.size();
            if (args.size() >= 4)
                insertAt = std::min<size_t>(std::max(0, args[3].toInt()), ctl->listRows.size());
            for (int row = (int)ctl->listRows.size(); row > (int)insertAt; --row) {
                for (const char* prefix : {"rowColor", "rowStyle", "rowActive"}) {
                    const std::string from = std::string(prefix) + std::to_string(row - 1);
                    const std::string to = std::string(prefix) + std::to_string(row);
                    auto value = ctl->fields.find(from);
                    if (value == ctl->fields.end()) ctl->fields.erase(to);
                    else ctl->fields[to] = value->second;
                }
            }
            for (const char* prefix : {"rowColor", "rowStyle", "rowActive"})
                ctl->fields.erase(std::string(prefix) + std::to_string(insertAt));
            if (ctl->selectedRow >= (int)insertAt) ++ctl->selectedRow;
            ctl->listRows.insert(ctl->listRows.begin() + insertAt, txt);
            ctl->listRowIds.insert(ctl->listRowIds.begin() +
                                   std::min(insertAt, ctl->listRowIds.size()), id);
            auto* font = Engine::instance().hasRenderer()?Engine::instance().renderer().getFont():nullptr;
            float lineH = font ? font->charHeight + 2 : 14;
            ctl->extentY = std::max(ctl->extentY, (float)ctl->listRows.size() * lineH);
            updateListContentHeight(ctl);
            Console::instance().printf(LogLevel::Debug, "addRow2: ctl='%s' id=%d txt='%s' rows=%zu", cname.c_str(), id, txt.c_str(), ctl->listRows.size());
            return VMValue(oldCount);
        } else {
            Console::instance().printf(LogLevel::Debug, "addRow2: FAIL ctl=%p cname='%s' args=%zu", (void*)ctl, cname.c_str(), args.size());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("clearList", [getListCtrl](const auto& args) -> VMValue {
        std::string cname = args.empty() ? "" : args[0].toString();
        auto* ctl = getListCtrl(cname);
        if (ctl) {
            ctl->listRows.clear();
            ctl->listRowIds.clear();
            ctl->selectedRow = -1;
            ctl->contentH = 0.0f;
            ctl->contentW = 0.0f;
            for (auto it = ctl->fields.begin(); it != ctl->fields.end();) {
                if (it->first.rfind("rowColor",0)==0 || it->first.rfind("rowStyle",0)==0 ||
                    it->first.rfind("rowActive",0)==0 || it->first.rfind("emailFlags",0)==0)
                    it = ctl->fields.erase(it);
                else ++it;
            }
            Console::instance().printf(LogLevel::Debug, "clearList: ctl='%s' ok", cname.c_str());
        }
        else Console::instance().printf(LogLevel::Debug, "clearList: FAIL ctl=NULL cname='%s'", cname.c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("setRowById", [getListCtrl,updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        auto* ctl = getListCtrl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        const std::string text = args[2].toString();
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i) {
            if (ctl->listRowIds[i] == id && i < ctl->listRows.size()) {
                ctl->listRows[i] = text;
                updateListContentHeight(ctl);
                return VMValue(1);
            }
        }
        ctl->listRowIds.push_back(id);
        ctl->listRows.push_back(text);
        updateListContentHeight(ctl);
        return VMValue(1);
    });
    tsInstance->registerNative("sort", [getListCtrl](const auto& args) -> VMValue {
        auto* ctl = getListCtrl(args.empty() ? "" : args[0].toString());
        if (!ctl) return VMValue(1);
        // Sort menuItems (popup menus) if present, otherwise listRows
        if (!ctl->menuItems.empty()) {
            const int selectedId=ctl->selectedRow>=0&&ctl->selectedRow<(int)ctl->menuItems.size()
                ?ctl->menuItems[(size_t)ctl->selectedRow].id:-1;
            const bool increasing=args.size()<2
                ? ctl->className!="GuiPopUpMenuCtrl" : args[1].toBool();
            const size_t offset=(size_t)std::clamp(args.size()>2?args[2].toInt():0,0,(int)ctl->menuItems.size());
            std::stable_sort(ctl->menuItems.begin()+(std::ptrdiff_t)offset,ctl->menuItems.end(),
                [increasing](const GuiControl::MenuItem& a, const GuiControl::MenuItem& b) {
                    const int order=strcasecmp(a.text.c_str(),b.text.c_str());
                    return increasing?order<0:order>0;
                });
            ctl->selectedRow=-1;
            for (size_t i=0;i<ctl->menuItems.size();++i)
                if (ctl->menuItems[i].id==selectedId) { ctl->selectedRow=(int)i; break; }
        } else if (!ctl->listRows.empty()) {
            int col = args.size() > 1 ? args[1].toInt() : 0;
            const bool increasing=args.size()<3||args[2].toBool();
            bool sortIncreasing = increasing;
            const ScriptObject* scriptObject=ctl->scriptObject();
            const std::string listClass=scriptObject?scriptObject->className:ctl->className;
            const bool fancyTextList=EngineClasses::isA(listClass,"ShellFancyTextList");
            int secondaryColumn=-1;
            bool secondaryIncreasing=true;
            auto columnForKey=[&](int key) {
                for (size_t i=0;i<ctl->listColumns.size();++i)
                    if (ctl->listColumns[i].id==key) return (int)i;
                return -1;
            };
            if (ctl->className == "GuiEmailBrowser"||fancyTextList) {
                const int sortKey = ctl->fields.count("sortColumnKey")
                    ? std::atoi(ctl->fields["sortColumnKey"].c_str()) : -1;
                col = columnForKey(sortKey);
                sortIncreasing = !ctl->fields.count("sortIncreasing") ||
                    ctl->fields["sortIncreasing"] == "1";
                if (fancyTextList) {
                    const int secondaryKey=ctl->fields.count("secondarySortColumnKey")
                        ?std::atoi(ctl->fields["secondarySortColumnKey"].c_str()):-1;
                    secondaryColumn=columnForKey(secondaryKey);
                    secondaryIncreasing=!ctl->fields.count("secondarySortIncreasing")||
                        ctl->fields["secondarySortIncreasing"]=="1";
                }
            }
            const int selectedRow=ctl->selectedRow;
            const int selectedId=selectedRow>=0&&selectedRow<(int)ctl->listRowIds.size()
                ?ctl->listRowIds[(size_t)selectedRow]:-1;
            auto getField = [](const std::string& s, int f) -> std::string {
                size_t start = 0;
                for (int i = 0; i < f; i++) {
                    size_t tab = s.find('\t', start);
                    if (tab == std::string::npos) return "";
                    start = tab + 1;
                }
                size_t end = s.find('\t', start);
                return s.substr(start, end - start);
            };
            // Sort indices so listRowIds travel with listRows for text lists.
            std::vector<size_t> idx(ctl->listRows.size());
            for (size_t i = 0; i < idx.size(); i++) idx[i] = i;
            auto compareColumn=[&](const std::string& left,const std::string& right,int column,bool ascending) {
                if (column<0) return 0;
                const std::string a=getField(left,column),b=getField(right,column);
                const std::string format=column<(int)ctl->listColumns.size()
                    ?lowerName(ctl->listColumns[(size_t)column].format):std::string();
                int order=0;
                if (format.find("numeric")!=std::string::npos||format.find("number")!=std::string::npos) {
                    const double x=std::strtod(a.c_str(),nullptr),y=std::strtod(b.c_str(),nullptr);
                    order=x<y?-1:x>y?1:0;
                } else order=strcasecmp(a.c_str(),b.c_str());
                return ascending?order:-order;
            };
            std::stable_sort(idx.begin(), idx.end(),
                [&](size_t a, size_t b) {
                    const int primary=compareColumn(ctl->listRows[a],ctl->listRows[b],col,sortIncreasing);
                    if (primary!=0) return primary<0;
                    return compareColumn(ctl->listRows[a],ctl->listRows[b],secondaryColumn,
                                         secondaryIncreasing)<0;
                });
            std::vector<std::string> sortedRows(ctl->listRows.size());
            std::vector<int> sortedIds(ctl->listRowIds.size());
            std::map<std::string, std::string> sortedStyles;
            for (size_t i = 0; i < idx.size(); i++) {
                sortedRows[i] = ctl->listRows[idx[i]];
                if (i < sortedIds.size()) sortedIds[i] = ctl->listRowIds[idx[i]];
                for (const char* prefix : {"rowColor", "rowStyle", "rowActive", "emailFlags"}) {
                    const auto oldField = ctl->fields.find(
                        std::string(prefix) + std::to_string(idx[i]));
                    if (oldField != ctl->fields.end())
                        sortedStyles[std::string(prefix) + std::to_string(i)] = oldField->second;
                }
            }
            ctl->listRows.swap(sortedRows);
            ctl->listRowIds.swap(sortedIds);
            for (auto it = ctl->fields.begin(); it != ctl->fields.end();) {
                if (it->first.rfind("rowColor", 0) == 0 || it->first.rfind("rowStyle", 0) == 0 ||
                    it->first.rfind("rowActive",0)==0 || it->first.rfind("emailFlags",0)==0)
                    it = ctl->fields.erase(it);
                else
                    ++it;
            }
            ctl->fields.insert(sortedStyles.begin(), sortedStyles.end());
            if (EngineClasses::isA(ctl->className,"GuiTextListCtrl")) {
                ctl->selectedRow=selectedRow>=0&&selectedRow<(int)ctl->listRows.size()?selectedRow:-1;
            } else {
                ctl->selectedRow=-1;
                for (size_t i=0;i<ctl->listRowIds.size();++i)
                    if (ctl->listRowIds[i]==selectedId) { ctl->selectedRow=(int)i; break; }
            }
        } else if ((ctl->className == "ShellTabGroupCtrl" || ctl->className == "GuiTabBookCtrl") &&
                   !ctl->tabs.empty()) {
            const int selectedId = ctl->selectedTab >= 0 && ctl->selectedTab < (int)ctl->tabs.size()
                ? ctl->tabs[(size_t)ctl->selectedTab].id : -1;
            std::stable_sort(ctl->tabs.begin(), ctl->tabs.end(),
                [](const GuiControl::Tab& a, const GuiControl::Tab& b) { return a.id < b.id; });
            ctl->selectedTab = -1;
            for (size_t i = 0; i < ctl->tabs.size(); ++i)
                if (ctl->tabs[i].id == selectedId) { ctl->selectedTab = (int)i; break; }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("refreshSelectedServer", [](const auto&) -> VMValue {
        auto* browser = Engine::instance().guiRenderer().findControl("GMJ_Browser");
        if (browser && browser->sbSelected >= 0 && browser->sbSelected < (int)browser->sbServers.size())
            Engine::instance().network().querySingleServer(browser->sbServers[browser->sbSelected].addr.toString().c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("querySingleServer", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        Engine::instance().network().querySingleServer(args[0].toString().c_str());
        return VMValue(1);
    });
    tsInstance->registerNative("insertIPAddress", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            Console::instance().setVariable("HUD::serverAddress", args[0].toString().c_str());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("findNextServer", [](const auto&) -> VMValue {
        auto* browser = Engine::instance().guiRenderer().findControl("GMJ_Browser");
        if (!browser || browser->sbServers.empty()) return VMValue(0);
        browser->sbSelected = (browser->sbSelected + 1) % (int)browser->sbServers.size();
        return VMValue(1);
    });
    // The server selected in the browser (null when none): the info window's three questions.
    auto selectedServer = []() -> const NetworkManager::ServerInfo* {
        auto* browser = Engine::instance().guiRenderer().findControl("GMJ_Browser");
        if (!browser || browser->sbSelected < 0 || browser->sbSelected >= (int)browser->sbServers.size()) return nullptr;
        return &browser->sbServers[(size_t)browser->sbSelected];
    };
    // Records (one per line): name, address, rules set, flags, game type, map, then the server's info text.
    tsInstance->registerNative("getServerInfoString", [selectedServer](const auto&) -> VMValue {
        const auto* server = selectedServer();
        if (!server) return VMValue("");
        std::string flags;
        auto addFlag = [&](bool on, const char* name) {
            if (!on) return;
            if (!flags.empty()) flags += ", ";
            flags += name;
        };
        addFlag(server->dedicated(), "Dedicated");
        addFlag(server->password, "Password");
        addFlag(server->linuxServer(), "Linux");
        addFlag(server->tournament, "Tournament");
        addFlag(server->status & 0x10, "No Smurfs");
        addFlag(server->status & 0x20, "Team Damage");
        std::string text = server->name + "\n" + server->addr.toString() + "\n" + server->mod + "\n" + flags + "\n" +
                           server->gameType + "\n" + server->map;
        if (!server->infoText.empty()) text += "\n" + server->infoText;
        return VMValue(text);
    });
    tsInstance->registerNative("getServerStatus", [selectedServer](const auto&) -> VMValue {
        const auto* server = selectedServer();
        if (!server) return VMValue("invalid");
        using Q = NetworkManager::ServerInfo::Query;
        switch (server->query) {
            case Q::Querying: return VMValue("querying");
            case Q::Responded: return VMValue("responded");
            case Q::Updating: return VMValue("updating");
            case Q::TimedOut: return VMValue("timedOut");
            default: return VMValue("new");
        }
    });
    // The roster exactly as the server sent it: team count, the teams, the player count, the players.
    tsInstance->registerNative("getServerContentString", [selectedServer](const auto&) -> VMValue {
        const auto* server = selectedServer();
        return VMValue(server ? server->statusString : std::string());
    });
    tsInstance->registerNative("setTitle", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->text = args[1].toString();
                Console::instance().printf(LogLevel::Debug, "setTitle: ctl='%s' title='%s'", args[0].toString().c_str(), ctl->text.c_str());
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setAltColor", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                // GM_TabFrame.setAltColor(bool): toggles the gold highlight frame
                ctl->fields["altColor"] = args[1].toBool() ? "1" : "0";
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setHeader", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            auto* ctl = getListCtrl(args[0].toString());
            if (ctl) {
                ctl->text = args[1].toString();
                Console::instance().printf(LogLevel::Debug, "setHeader: ctl='%s' header='%s'", args[0].toString().c_str(), args[1].toString().c_str());
            }
        }
        return VMValue(1);
    });
    tsInstance->registerNative("addServerQueryRow", [](const auto& args) -> VMValue {
        if (args.size() >= 2) {
            std::string addr = args[0].toString();
            std::string info = args[1].toString();
            Console::instance().printf(LogLevel::Debug, "addServerQueryRow: addr='%s' info='%s'", addr.c_str(), info.c_str());
        }
        return VMValue(1);
    });

    // Container/spatial queries backed by the native world collision/object data.
    struct ContainerHit { std::string id; float distance; };
    static std::vector<ContainerHit> s_containerHits;
    static size_t s_containerIndex = 0;
    static float s_containerCurrentDistance = 0.0f;
    auto parsePoint = [](const std::string& value) {
        Point3F point{};
        std::istringstream stream(value);
        stream >> point.x >> point.y >> point.z;
        return point;
    };
    tsInstance->registerNative("InitContainerRadiusSearch", [parsePoint](const auto& args) -> VMValue {
        s_containerHits.clear();
        s_containerIndex = 0;
        s_containerCurrentDistance = 0.0f;
        if (args.size() < 2) return VMValue(0);
        const Point3F center = parsePoint(args[0].toString());
        const float radius = std::max(0.0f, args[1].toFloat());
        const auto& player = Engine::instance().game().player();
        const Point3F playerPos = player.position();
        const float playerDistance = std::sqrt(
            (playerPos.x - center.x) * (playerPos.x - center.x) +
            (playerPos.y - center.y) * (playerPos.y - center.y) +
            (playerPos.z - center.z) * (playerPos.z - center.z));
        if (playerDistance <= radius)
            s_containerHits.push_back({"Player", playerDistance});
        for (const auto& object : Engine::instance().game().world().objects()) {
            const float dx = object.pos.x - center.x;
            const float dy = object.pos.y - center.y;
            const float dz = object.pos.z - center.z;
            const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (distance <= radius)
                s_containerHits.push_back({object.label.empty() ? object.shapeName : object.label, distance});
        }
        std::stable_sort(s_containerHits.begin(), s_containerHits.end(),
            [](const ContainerHit& left, const ContainerHit& right) {
                return left.distance < right.distance;
            });
        return VMValue(1);
    });
    tsInstance->registerNative("containerSearchNext", [](const auto&) -> VMValue {
        if (s_containerIndex >= s_containerHits.size()) return VMValue(0);
        s_containerCurrentDistance = s_containerHits[s_containerIndex].distance;
        return VMValue(s_containerHits[s_containerIndex++].id);
    });
    tsInstance->registerNative("containerRayCast", [parsePoint](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const Point3F origin = parsePoint(args[0].toString());
        const Point3F end = parsePoint(args[1].toString());
        Point3F direction{end.x - origin.x, end.y - origin.y, end.z - origin.z};
        const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
        if (length <= 0.0001f) return VMValue("");
        direction.x /= length; direction.y /= length; direction.z /= length;
        float distance = length;
        Point3F hit{}, normal{};
        std::string hitId;
        if (Engine::instance().game().world().collision().raycast(origin, direction, length,
                                                                  distance, hit, normal))
            hitId = "Terrain";
        auto raySphere = [&](const Point3F& center, float radius, const char* id) {
            const Point3F offset{origin.x - center.x, origin.y - center.y, origin.z - center.z};
            const float projection = offset.x * direction.x + offset.y * direction.y + offset.z * direction.z;
            const float discriminant = projection * projection -
                (offset.x * offset.x + offset.y * offset.y + offset.z * offset.z - radius * radius);
            if (discriminant < 0.0f) return;
            const float firstHit = -projection - std::sqrt(discriminant);
            if (firstHit < 0.0f || firstHit > distance) return;
            distance = firstHit;
            hit = {origin.x + direction.x * distance,
                   origin.y + direction.y * distance,
                   origin.z + direction.z * distance};
            normal = {hit.x - center.x, hit.y - center.y, hit.z - center.z};
            const float normalLength = std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
            if (normalLength > 0.0001f) {
                normal.x /= normalLength; normal.y /= normalLength; normal.z /= normalLength;
            }
            hitId = id;
        };
        raySphere(Engine::instance().game().player().position(), 0.5f, "Player");
        for (const auto& object : Engine::instance().game().world().objects()) {
            const float radius = std::max(0.5f, object.boundsRadius);
            const std::string id = object.label.empty() ? object.shapeName : object.label;
            raySphere(object.pos, radius, id.empty() ? "WorldObject" : id.c_str());
        }
        if (hitId.empty())
            return VMValue("");
        char result[160];
        snprintf(result, sizeof(result), "%s\t%.3f %.3f %.3f\t%.3f %.3f %.3f",
                 hitId.c_str(), hit.x, hit.y, hit.z, normal.x, normal.y, normal.z);
        return VMValue(result);
    });
    tsInstance->registerNative("containerSearchCurrDist", [](const auto&) -> VMValue {
        return VMValue((double)s_containerCurrentDistance);
    });
    tsInstance->registerNative("containerSearchCurrRadDamageDist", [](const auto&) -> VMValue {
        return VMValue((double)s_containerCurrentDistance);
    });
    tsInstance->registerNative("calcExplosionCoverage", [parsePoint](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(1.0);
        const Point3F origin = parsePoint(args[0].toString());
        const std::string targetId = args[1].toString();
        Point3F target = Engine::instance().game().player().position();
        if (targetId != "Player") {
            bool found = false;
            for (const auto& object : Engine::instance().game().world().objects()) {
                const std::string id = object.label.empty() ? object.shapeName : object.label;
                if (id == targetId) {
                    target = object.pos;
                    found = true;
                    break;
                }
            }
            if (!found) return VMValue(1.0);
        }
        Point3F direction{target.x - origin.x, target.y - origin.y, target.z - origin.z};
        const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
        if (length <= 0.0001f) return VMValue(1.0);
        direction.x /= length; direction.y /= length; direction.z /= length;
        float hitDistance = 0.0f;
        Point3F hit{}, normal{};
        return VMValue(Engine::instance().game().world().collision().raycast(
            origin, direction, std::max(0.0f, length - 0.05f), hitDistance, hit, normal) ? 0.0 : 1.0);
    });

    // Misc startup stubs
    tsInstance->registerNative("setModPaths", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            Console::instance().setVariable("modPath", args[0].toString().c_str());
            Console::instance().printf(LogLevel::Info, "setModPaths: %s", args[0].toString().c_str());
        }
        return VMValue(1);
    });
    // ResManager::getModPaths: the path list setModPaths stored.
    tsInstance->registerNative("getModPaths", [](const auto&) -> VMValue {
        return VMValue(std::string(Console::instance().getStringVariable("modPath")));
    });
    tsInstance->registerNative("setEchoFileLoads", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().setVariable("echoFileLoads", args[0].toInt() ? "1" : "0");
        return VMValue(1);
    });
    tsInstance->registerNative("isFunction", [this](const auto& args) -> VMValue {
        return VMValue(!args.empty() && tsInstance->isFunction(args[0].toString()) ? 1 : 0);
    });
    tsInstance->registerNative("setPureServer", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().setVariable("pref::pureServer", args[0].toInt() ? "1" : "0");
        return VMValue(1);
    });
    tsInstance->registerNative("telnetSetParameters", [](const auto& args) -> VMValue {
        if (args.size() >= 3)
            RemoteDebug::setTelnetParameters(args[0].toInt(), args[1].toString(), args[2].toString());
        return VMValue("");
    });
    tsInstance->registerNative("addCardProfile", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            Console::instance().printf(LogLevel::Debug, "addCardProfile: %s", args[0].toString().c_str());
        }
        return VMValue(1);
    });
    tsInstance->registerNative("enableImmersion", [](const auto& args) -> VMValue {
        if (!args.empty()) Console::instance().setVariable("pref::immersion", args[0].toInt() ? "1" : "0");
        return VMValue(1);
    });
    tsInstance->registerNative("isT2UkBuild", [](const auto&) -> VMValue { return VMValue(0); });
    tsInstance->registerNative("isKoreanBuild", [](const auto&) -> VMValue { return VMValue(0); });
    // Renderer supports windowed mode, so no driver is fullscreen-only.
    tsInstance->registerNative("isDeviceFullScreenOnly", [](const auto&) -> VMValue { return VMValue(0); });
    tsInstance->registerNative("isJoystickDetected", [](const auto&) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        return VMValue(Engine::instance().platform().hasJoystick() ? 1 : 0);
#endif
    });
    tsInstance->registerNative("enableJoystick", [this](const auto&) -> VMValue {
#ifdef TORCH_DEDICATED
        return VMValue(0);
#else
        if (!Engine::instance().platform().hasJoystick()) return VMValue(0);
        tsInstance->setGlobal("$pref::Input::JoystickEnabled", VMValue(1));
        return VMValue(1);
#endif
    });
    tsInstance->registerNative("disableJoystick", [this](const auto&) -> VMValue {
        tsInstance->setGlobal("$pref::Input::JoystickEnabled", VMValue(0));
        return VMValue(1);
    });
    // Driver-info dialog: VENDOR\RENDERER\VERSION\EXTENSIONS captured at renderer init.
    tsInstance->registerNative("getVideoDriverInfo", [](const auto&) -> VMValue {
        const std::string& info = Engine::instance().renderer().gpuDriverInfo();
        if (!info.empty()) return VMValue(info);
        return VMValue("Unknown\tUnknown\tUnknown\t");
    });
    tsInstance->registerNative("getControlObjectSpeed", [](const auto&) -> VMValue {
        const auto velocity = Engine::instance().game().player().velocity();
        return VMValue(std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y +
                                 velocity.z * velocity.z));
    });
    tsInstance->registerNative("getControlObjectAltitude", [](const auto&) -> VMValue {
        const auto position = Engine::instance().game().player().position();
        const float ground = Engine::instance().game().world().getHeight(position.x, position.z);
        return VMValue(position.y - ground);
    });
    tsInstance->registerNative("getDamageLevel", [](const auto& args) -> VMValue {
        if (!args.empty()) {
            ScriptObjectState state;
            char* end = nullptr;
            const std::string value = args[0].toString();
            const long id = std::strtol(value.c_str(), &end, 10);
            if (end && *end == '\0' && id > 0 && ScriptEngine::instance().objectState((int)id, state))
                return VMValue(state.hasMaxHealth
                    ? damageLevelForHealth(state.health, state.maxHealth) : 0.0f);
            if (auto* object = ScriptEngine::instance().findObject(value.c_str()))
                return object->fields["damageLevel"];
            return VMValue(0.0f);
        }
        const auto& player = Engine::instance().game().player();
        return VMValue(damageLevelForHealth(player.health(), player.maxHealth()));
    });
    tsInstance->registerNative("lockMouse", [](const auto& args) -> VMValue {
        const bool locked = !args.empty() && args[0].toBool();
        Engine::instance().platform().setRelativeMouse(locked);
        Engine::instance().platform().showMouse(!locked);
        return VMValue(1);
    });
    // Save/validate dialogs ask whether a file name could be written. The
    // scripts pass either "prefs/xxx" or "base/prefs/xxx", so strip any data-
    // root prefix ("base/", "data/") before joining against write roots.
    // Check (in order): existing files must be writable; new files need a
    // writable parent directory. Candidate roots are outputDir/base,
    // outputDir, dataDir, and the raw path.
    tsInstance->registerNative("isWriteableFileName", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string path = args[0].toString();
        if (path.empty() || path.back() == '/' || path.back() == '\\') return VMValue(0);
        std::string stripped = path;
        if (stripped.rfind("base/", 0) == 0 || stripped.rfind("data/", 0) == 0)
            stripped = stripped.substr(stripped.find('/') + 1);
        std::string outDir = Console::instance().getStringVariable("outputDir", "");
        std::string dataDir = Console::instance().getStringVariable("dataDir", "");
        std::vector<std::string> candidates;
        if (!outDir.empty()) candidates.push_back(outDir + "/base/" + stripped);
        if (!outDir.empty()) candidates.push_back(outDir + "/" + stripped);
        if (!dataDir.empty()) candidates.push_back(dataDir + "/" + stripped);
        if (!outDir.empty()) candidates.push_back(outDir + "/base/" + path);
        if (!dataDir.empty()) candidates.push_back(dataDir + "/" + path);
        candidates.push_back(path);
        for (auto& c : candidates) {
            struct stat st;
            if (stat(c.c_str(), &st) == 0)
                return access(c.c_str(), W_OK) == 0 ? VMValue(1) : VMValue(0);
            auto slash = c.rfind('/');
            std::string dir = slash == std::string::npos ? "." : c.substr(0, slash);
            if (dir.empty()) dir = ".";
            if (stat(dir.c_str(), &st) == 0 && access(dir.c_str(), W_OK) == 0) return VMValue(1);
        }
        return VMValue(0);
    });
    // The options dialog greys the gamma slider unless this is set.
    tsInstance->setGlobal("$Video::setGammaCorrectionSupported", VMValue(1));
    tsInstance->registerNative("videoSetGammaCorrection", [](const auto& args) -> VMValue {
        // The options slider runs 0..1; 0.5 + 1.5 * value is the gamma applied
        // to the finished frame (the stock default of 0.386 is about 1.08).
        // An unset pref arrives as an empty string; that is not a gamma of 0.
        if (!args.empty() && !args[0].toString().empty())
            Engine::instance().platform().setGamma(0.5f + 1.5f * std::clamp((float)args[0].toDouble(), 0.0f, 1.0f));
        return VMValue(1);
    });
    tsInstance->registerNative("enableWinConsole", [](const auto& args) -> VMValue {
        if (!args.empty() && args[0].toBool()) {
            static bool enabled = false;
            if (!enabled) { enabled = true; }
        }
        return VMValue(1);
    });

    // ===== ActionMap bind/bindCmd/unbind/copyBind =====
    // T2 ActionMap method signatures:
    //   bind(device, key, [flags, modifier,] command)
    //   bindCmd(device, key, cmdOn, cmdOff)
    //   unbind(device, key)
    //   copyBind(sourceMap, command)
    // When called as obj.method(), the VM passes the object name as args[0].

    // Map: (objectName, device, keyName) → command string
    // Storage lives in the shared actionBindingStore() (see script_engine.h).
    auto& s_actionBinds = actionBindingStore();

    auto parseDevice = actionMapDeviceIndex;

    tsInstance->registerNative("bind", [&s_actionBinds, parseDevice](const auto& args) -> VMValue {
        // Method call: args[0] = objectName, rest = T2 bind args
        // Standalone: args = T2 bind args (no objectName)
        size_t start = 0;
        std::string objName;
        // Detect method call: if first arg is an existing ScriptObject, it's the object name
        if (!args.empty()) {
            auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
            const std::string candidate = args[0].toString();
            if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                candidate == "observerMap") {
                objName = args[0].toString();
                start = 1;
            }
        }
        // T2 bind(device, key, [flags, modifier,] command)
        if (args.size() - start < 3) {
            Console::instance().printf(LogLevel::Debug, "TS: bind() needs at least 3 args (device, key, command)");
            return VMValue(0);
        }
        int device = parseDevice(args[start].toString());
        if (device < 0) { Console::instance().printf(LogLevel::Debug, "TS: bind unknown device '%s'", args[start].toString().c_str()); return VMValue(0); }
        std::string keyName = args[start + 1].toString();
        // The command is always the last non-flag arg. Simple approach: last arg is always the command.
        std::string command = args.back().toString();
        // A remap replaces the previous key for this command on the same map.
        // Keeping both entries makes getBinding() return a stale key and causes
        // saved maps to lose the newly selected binding.
        for (auto it = s_actionBinds.begin(); it != s_actionBinds.end();) {
            const auto& [existingKey, existingBind] = *it;
            const auto& [existingMap, existingDevice, existingName] = existingKey;
            if (existingMap == objName && existingDevice == device &&
                (existingBind.cmdOn == command || existingName == keyName))
                it = s_actionBinds.erase(it);
            else
                ++it;
        }
        // Store binding
        ActionBinding bound;
        if (!makeActionBind(args, start, bound)) return VMValue(0);
        auto key = std::make_tuple(objName, device, keyName);
        s_actionBinds[key] = bound;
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
                } else if (device == 1 && keyName.rfind("button", 0) == 0) {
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
        return VMValue(1);
    });

    // ActionMap::isInverted / getDeadZone / getScale (device, action).
    auto findBind = [&s_actionBinds, parseDevice](const auto& args) -> const ActionBinding* {
        if (args.size() < 3) return nullptr;
        const std::string map = args[0].toString();
        const int device = parseDevice(args[1].toString());
        const std::string action = args[2].toString();
        ScriptObject* mapObject = ScriptEngine::instance().findObject(map.c_str());
        for (const auto& [key, bind] : s_actionBinds) {
            const auto& [bindMap, bindDevice, bindName] = key;
            if (bindDevice != device || strcasecmp(bindName.c_str(), action.c_str()) != 0) continue;
            ScriptObject* bindObject = ScriptEngine::instance().findObject(bindMap.c_str());
            if ((mapObject && bindObject == mapObject) || equalInputName(bindMap,map)) return &bind;
        }
        Console::instance().printf(LogLevel::Error, "The input event specified by %s %s is not in this action map!",
                                   args[1].toString().c_str(), action.c_str());
        return nullptr;
    };
    tsInstance->registerNative("ActionMap::isInverted", [findBind](const auto& args) -> VMValue {
        const ActionBinding* bind = findBind(args);
        return VMValue(bind && (bind->flags & ActionBinding::Inverted) ? 1 : 0);
    });
    tsInstance->registerNative("ActionMap::getScale", [findBind](const auto& args) -> VMValue {
        const ActionBinding* bind = findBind(args);
        return VMValue(bind && (bind->flags & ActionBinding::HasScale) ? bind->scaleFactor : 1.0f);
    });
    tsInstance->registerNative("ActionMap::getDeadZone", [findBind](const auto& args) -> VMValue {
        const ActionBinding* bind = findBind(args);
        if (!bind) return VMValue("");
        if (!(bind->flags & ActionBinding::HasDeadZone)) return VMValue("0 0");
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "%f %f", bind->deadZoneBegin, bind->deadZoneEnd);
        return VMValue(buffer);
    });
    tsInstance->registerNative("bindcmd", [&s_actionBinds, parseDevice](const auto& args) -> VMValue {
        size_t start = 0;
        std::string objName;
        if (!args.empty()) {
            auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
            const std::string candidate = args[0].toString();
            if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                candidate == "observerMap") { objName = candidate; start = 1; }
        }
        if (args.size() - start < 4) return VMValue(0);
        int device = parseDevice(args[start].toString());
        if (device < 0) return VMValue(0);
        std::string keyName = args[start + 1].toString();
        std::string cmdOn = args[start + 2].toString();
        std::string cmdOff = args[start + 3].toString();
        auto key = std::make_tuple(objName, device, keyName);
        s_actionBinds[key] = {cmdOn, cmdOff, true};
        Console::instance().printf(LogLevel::Debug, "TS: bindcmd(%s, %d, '%s') on='%s' off='%s'",
            objName.empty() ? "?" : objName.c_str(), device, keyName.c_str(), cmdOn.c_str(), cmdOff.c_str());
        return VMValue(1);
    });

    tsInstance->registerNative("unbind", [&s_actionBinds, parseDevice](const auto& args) -> VMValue {
        size_t start = 0;
        std::string objName;
        if (!args.empty()) {
            auto* obj = ScriptEngine::instance().findObject(args[0].toString().c_str());
            const std::string candidate = args[0].toString();
            if (obj || candidate == "moveMap" || candidate == "GlobalActionMap" ||
                candidate == "observerMap") { objName = candidate; start = 1; }
        }
        if (args.size() - start < 2) return VMValue(0);
        int device = parseDevice(args[start].toString());
        std::string keyName = args[start + 1].toString();
        auto key = std::make_tuple(objName, device, keyName);
        s_actionBinds.erase(key);
        return VMValue(1);
    });

    tsInstance->registerNative("copybind", [&s_actionBinds](const auto& args) -> VMValue {
        if (args.size() < 3) return VMValue(0);
        const std::string dest = args[0].toString();
        const std::string source = args[1].toString();
        const std::string command = args[2].toString();
        for (const auto& [key, binding] : s_actionBinds) {
            const auto& [map, device, keyName] = key;
            if (map == source && binding.cmdOn == command) {
                s_actionBinds[{dest, device, keyName}] = binding;
                return VMValue(1);
            }
        }
        return VMValue(0);
    });
    auto setActionMapPushed = [](const auto& args, bool pushed) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str());
        if (!object || object->className != "ActionMap") return VMValue(0);
        static int pushCounter = 0;
        // Pushing an already-pushed map keeps its place in the stack.
        if (pushed && !object->internals["__pushed"].toBool()) object->internals["__pushSeq"] = VMValue(++pushCounter);
        object->internals["__pushed"] = VMValue(pushed ? 1 : 0);
        return VMValue(1);
    };
    tsInstance->registerNative("push", [setActionMapPushed](const auto& args) {
        return setActionMapPushed(args, true);
    });
    tsInstance->registerNative("pop", [setActionMapPushed](const auto& args) {
        return setActionMapPushed(args, false);
    });

    // ActionMap::save(fileName, isAppend) — serialize this map's binds into a
    // reloadable .cs (exec-able). Header line must be exactly
    // "// Tribes 2 Input Map File" for isMapFile() validation.
    auto deviceName = actionMapDeviceName;
    auto actionMapWrite = [&s_actionBinds, deviceName](const std::string& objName, const std::string& path, bool append) -> int {
        std::string outDir = Console::instance().getStringVariable("outputDir", "");
        if (outDir.empty()) return 0;
        std::string modPath = Console::instance().getStringVariable("modPath", "base");
        std::string fullPath = outDir + "/" + modPath + "/" + path;
        auto slash = fullPath.rfind('/');
        if (slash != std::string::npos) {
            std::string dir = fullPath.substr(0, slash);
            std::error_code directoryError; std::filesystem::create_directory(dir, directoryError);
        }
        FILE* f = fopen(fullPath.c_str(), append ? "a" : "w");
        if (!f) return 0;
        if (!append) fprintf(f, "// Tribes 2 Input Map File\n// ActionMap: %s\n", objName.c_str());
        // Native controls use the same movement state as the ActionMap. If a
        // script-side map was only partially reconstructed, materialize the
        // native movement bindings before serializing so the T2 prefs file is
        // still complete and reloadable.
        if (objName == "moveMap") {
            const std::pair<const char*, const char*> actions[] = {
                {"forward", "moveforward"}, {"backward", "movebackward"},
                {"left", "moveleft"}, {"right", "moveright"},
                {"jump", "jump"}, {"jet", "jet"},
            };
            for (const auto& [action, command] : actions) {
                bool present = false;
                for (const auto& [key, binding] : s_actionBinds) {
                    if (std::get<0>(key) == objName && binding.cmdOn == command) {
                        present = true;
                        break;
                    }
                }
                if (!present) {
                    const int sc = Engine::instance().getBind(action);
                    const char* keyName = GuiRenderer::scancodeToKeyName(sc);
                    if (keyName && *keyName) {
                        const auto key = std::make_tuple(objName, 0, std::string(keyName));
                        if (s_actionBinds.find(key) == s_actionBinds.end())
                            s_actionBinds[key] = {command, "", false};
                    }
                }
            }
        }
        for (auto& [k, be] : s_actionBinds) {
            const auto& [obj, dev, key] = k;
            if (obj != objName) continue;
            if (be.isCmd) {
                // Commands are stored as script text; quote them (escaping any
                // embedded quotes) so the line is valid, reloadable TS.
                auto q = [](const std::string& s) -> std::string {
                    std::string r = "\"";
                    for (char c : s) { if (c == '"' || c == '\\') r += '\\'; r += c; }
                    return r + "\"";
                };
                fprintf(f, "%s.bindCmd(%s, \"%s\", %s, %s);\n", obj.c_str(),
                    deviceName(dev), key.c_str(), q(be.cmdOn).c_str(), q(be.cmdOff).c_str());
            } else {
                fprintf(f, "%s.bind(%s, \"%s\", %s);\n", obj.c_str(),
                    deviceName(dev), key.c_str(), be.cmdOn.c_str());
            }
        }
        fprintf(f, "// End\n");
        fclose(f);
        return 1;
    };
    tsInstance->registerNative("actionmap::save", [actionMapWrite](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string objName = args[0].toString();
        std::string path = args.size() > 1 ? args[1].toString() : "";
        if (path.empty()) return VMValue(0);
        bool append = false;
        if (args.size() > 2) {
            std::string a = args[2].toString();
            for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
            append = (a == "true" || a == "1");
        }
        const int result = actionMapWrite(objName, path, append);
        return VMValue(result);
    });

    // ActionMap::getBinding(command) returns device<TAB>event. Retail cockpit
    // setup copies the binding using both fields, including mouse axes/buttons.
    auto sameRemappableCommand = [](const std::string& left, const std::string& right) {
        return left == right ||
            (left == "jet" && right == "mouseJet") ||
            (left == "mouseJet" && right == "jet");
    };
    tsInstance->registerNative("actionmap::getbinding", [&s_actionBinds, sameRemappableCommand](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const std::string objName = args[0].toString();
        const std::string action = args[1].toString();
        auto& engine = ScriptEngine::instance();
        const auto* mapObject = engine.findObject(objName.c_str());
        for (const auto& [k, be] : s_actionBinds) {
            const auto& [obj, dev, key] = k;
            if (!be.isCmd && sameRemappableCommand(be.cmdOn, action) &&
                (equalInputName(obj,objName) || (mapObject && engine.findObject(obj.c_str()) == mapObject)))
                return VMValue(std::string(actionMapDeviceName(dev)) + "\t" + key);
        }
        return VMValue("");
    });

    tsInstance->registerNative("actionmap::getcommand", [&s_actionBinds, parseDevice, sameRemappableCommand](const auto& args) -> VMValue {
        // getCommand(device, key) — return the command bound to (thisMap, device, key),
        // or "" if the key is not bound on the calling map.
        if (args.size() < 3) return VMValue("");
        std::string objName = args[0].toString();
        int device = parseDevice(args[1].toString());
        std::string keyName = args[2].toString();
        if (device < 0) return VMValue("");
        auto key = std::make_tuple(objName, device, keyName);
        auto it = s_actionBinds.find(key);
        if (it != s_actionBinds.end())
            return VMValue(sameRemappableCommand(it->second.cmdOn, "mouseJet") ? "mouseJet" : it->second.cmdOn);
        return VMValue("");
    });

    // getResolution — returns "width height"
    // Video::getResolution: the current screen mode, "width height bpp".
    tsInstance->registerNative("getResolution", [](const auto&) -> VMValue {
        auto& platform = Engine::instance().platform();
        return VMValue(std::to_string(platform.width()) + " " + std::to_string(platform.height()) + " 32");
    });

    // getWord — extract Nth space-delimited word from a string
    tsInstance->registerNative("getWord", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        const int index = args.size() > 1 ? args[1].toInt() : 0;
        return index >= 0 && index < (int)words.size() ? VMValue(words[index]) : VMValue("");
    });

    tsInstance->registerNative("getWordCount", [](const auto& args) -> VMValue {
        return VMValue((int32_t)splitScriptWords(args.empty() ? "" : args[0].toString()).size());
    });

    // firstWord — returns first word
    tsInstance->registerNative("firstWord", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const auto words = splitScriptWords(args[0].toString());
        return words.empty() ? VMValue("") : VMValue(words.front());
    });

    // ─── Warrior setup / options missing natives ──────────────────────

    // quit() — exit the engine
    tsInstance->registerNative("quit", [](const auto&) -> VMValue {
        Engine::instance().quit();
        return VMValue(1);
    });

    // Canvas.getContent(): SimObject::getId of the base content panel.
    tsInstance->registerNative("getContent", [](const auto&) -> VMValue {
        auto& gui = Engine::instance().guiRenderer();
        if (auto* control = gui.getDialog(0))
            if (ScriptObject* object = ScriptEngine::instance().findObject(control->name.c_str()))
                return VMValue(ScriptEngine::instance().objectId(object));
        return VMValue(-1);
    });

    // Canvas.repaint() — no-op (continuous rendering)
    // (already registered at line 2730)

    // addScheme(id, r, g, b) — store a color scheme on a popup menu control
    // Called as %this.addScheme(idx, r, g, b) — args[0] is objName
    tsInstance->registerNative("addScheme", [getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 5) return VMValue(0);
        std::string objName = args[0].toString();
        int idx = args[1].toInt();
        const std::string normal=args[2].toString(),highlight=args[3].toString(),selected=args[4].toString();
        auto* obj = ScriptEngine::instance().findObject(objName.c_str());
        if (obj) {
            obj->fields["schemeColor"+std::to_string(idx)]=VMValue(normal);
            obj->fields["schemeColorHL"+std::to_string(idx)]=VMValue(highlight);
            obj->fields["schemeColorSEL"+std::to_string(idx)]=VMValue(selected);
        }
        if (auto* ctl=getListCtrl(objName)) {
            const std::string suffix=std::to_string(idx);
            ctl->fields["schemeColor"+suffix]=normal;
            ctl->fields["schemeColorHL"+suffix]=highlight;
            ctl->fields["schemeColorSEL"+suffix]=selected;
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setEnumContent", [getListCtrl](const auto& args) -> VMValue {
        if (args.size()<3) return VMValue("");
        auto* menu=getListCtrl(args[0].toString());
        if (!menu) return VMValue("");
        ScriptObject* enumObject=ScriptEngine::instance().findObject(args[1].toString().c_str());
        if (!enumObject) {
            for (const auto& [key,candidate]:ScriptEngine::instance().objects)
                if (candidate&&lowerName(candidate->className)==lowerName(args[1].toString())) {
                    enumObject=candidate; break;
                }
        }
        if (!enumObject) return VMValue("");
        std::string names;
        for (const auto& [field,value]:enumObject->fields)
            if (lowerName(field)==lowerName(args[2].toString())) { names=value.toString(); break; }
        for (char& c:names) if (c==','||c=='\t'||c=='\r'||c=='\n'||c=='['||c==']') c=' ';
        std::istringstream stream(names);
        int nextId=0;
        for (std::string entry;stream>>entry;) {
            int id=nextId;
            std::string text=entry;
            const size_t equal=entry.find('=');
            if (equal!=std::string::npos) {
                char* end=nullptr;
                const long parsed=std::strtol(entry.c_str()+equal+1,&end,10);
                if (end&&*end=='\0'&&parsed>=std::numeric_limits<int>::min()&&parsed<=std::numeric_limits<int>::max())
                    id=(int)parsed;
                text=entry.substr(0,equal);
            }
            menu->menuItems.push_back({id,std::move(text),false,0});
            nextId++;
        }
        return VMValue("");
    });






    // getDesktopResolution() — return the native window resolution, not the
    // stock logical GUI canvas size.
    tsInstance->registerNative("getDesktopResolution", [](const auto&) -> VMValue {
        const auto [w, h] = Engine::instance().platform().desktopSize();
        return VMValue(std::to_string(w) + " " + std::to_string(h));
    });

    // toggleFullscreen() (Alt+Enter): switch between the full screen and
    // windowed modes the video prefs remember.
    tsInstance->registerNative("toggleFullscreen", [](const auto&) -> VMValue {
        auto& platform = Engine::instance().platform();
        const bool toFull = !Engine::instance().renderer().config().fullscreen;
        int w = platform.width(), h = platform.height(), bpp = 32;
        if (TorqueScript* ts = ScriptEngine::instance().ts()) {
            const std::string pref = ts->getGlobal(toFull ? "$pref::Video::resolution"
                                                          : "$pref::Video::windowedRes").toString();
            int pw = 0, ph = 0, pb = 0;
            if (sscanf(pref.c_str(), "%d %d %d", &pw, &ph, &pb) >= 2 && pw > 0 && ph > 0) {
                w = pw; h = ph;
                if (pb > 0) bpp = pb;
            }
        }
        if (!toFull) {
            // A windowed mode has to fit inside the desktop.
            const auto [dw, dh] = platform.desktopSize();
            if (w >= dw || h >= dh) { w = std::max(640, dw * 3 / 4); h = std::max(480, dh * 3 / 4); }
        }
        const bool ok = applyScreenMode(w, h, bpp, toFull);
        Console::instance().printf(LogLevel::Info, "toggleFullscreen: %s %dx%d (%s)", toFull ? "full screen" : "windowed",
                                   w, h, ok ? "ok" : "failed");
        return VMValue(ok ? 1 : 0);
    });

    // getResolutionList() returns Torque's TAB-delimited width/height/bpp rows.
    tsInstance->registerNative("getResolutionList", [](const auto&) -> VMValue {
        const int width = Engine::instance().platform().width();
        const int height = Engine::instance().platform().height();
        // The modes the display reports, plus the classic sizes the shell
        // always offered and the current window size.
        std::vector<std::pair<int, int>> modes = Engine::instance().platform().displayModes();
        for (auto m : std::vector<std::pair<int, int>>{{640, 480}, {800, 600}, {1024, 768}, {1280, 720},
                                                        {1280, 1024}, {1920, 1080}, {width, height}})
            if (m.first <= std::max(width, 1920) && std::find(modes.begin(), modes.end(), m) == modes.end())
                modes.push_back(m);
        modes.erase(std::remove_if(modes.begin(), modes.end(),
                                   [](const auto& m) { return m.first < 640 || m.second < 480; }), modes.end());
        std::sort(modes.begin(), modes.end());
        std::string result;
        for (const auto& [modeWidth, modeHeight] : modes) {
            if (!result.empty()) result += '\t';
            result += std::to_string(modeWidth) + " " + std::to_string(modeHeight) + " 32";
        }
        return VMValue(result);
    });

    // getDisplayDeviceList() — return "OpenGL"
    tsInstance->registerNative("getDisplayDeviceList", [](const auto&) -> VMValue {
        return VMValue("OpenGL");
    });

    tsInstance->registerNative("setScreenMode", [](const auto& args) -> VMValue {
        if (args.size() < 4) return VMValue(0);
        return VMValue(applyScreenMode(args[0].toInt(), args[1].toInt(), args[2].toInt(),
                                       args[3].toBool()) ? 1 : 0);
    });

    tsInstance->registerNative("setDisplayDevice", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string device = args[0].toString();
        for (char& c : device) c = (char)std::tolower((unsigned char)c);
        if (device != "opengl") return VMValue(0);
        // setDisplayDevice(device, width, height, bpp, fullScreen)
        if (args.size() >= 5)
            return VMValue(applyScreenMode(args[1].toInt(), args[2].toInt(), args[3].toInt(),
                                           args[4].toBool()) ? 1 : 0);
        return VMValue(1);
    });

    tsInstance->registerNative("setVerticalSync", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto& config = Engine::instance().renderer().config();
        config.vsync = args[0].toBool();
        Engine::instance().platform().setVSync(config.vsync);
        return VMValue(1);
    });
    // The Options dialog only offers the vsync toggle where the swap interval can change.
    tsInstance->setGlobal("$SwapIntervalSupported", VMValue(1));

    // writeLine(objName, line) — write a line to a FileObject's buffer
    tsInstance->registerNative("writeLine", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        std::string objName = args[0].toString();
        std::string line = args[1].toString();
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue(0);
        // Append to the internal buffer (same as read data)
        auto dit = sobj->internals.find("__fo_data");
        if (dit != sobj->internals.end()) {
            dit->second.str += line + "\n";
        } else {
            sobj->internals["__fo_data"] = VMValue(line + "\n");
            sobj->internals["__fo_pos"] = VMValue(0);
        }
        return VMValue(1);
    });

    // openForWrite(objName, path) — create an empty file object for writing
    tsInstance->registerNative("openForWrite", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string objName = args[0].toString();
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue(0);
        sobj->internals["__fo_data"] = VMValue(std::string());
        sobj->internals["__fo_pos"] = VMValue(0);
        sobj->internals["__fo_path"] = VMValue(args.size() > 1 ? args[1].toString() : "");
        return VMValue(1);
    });

    // openForAppend(objName, path) — open for appending
    tsInstance->registerNative("openForAppend", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string objName = args[0].toString();
        std::string path = args.size() > 1 ? args[1].toString() : "";
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue(0);
        // Try to read existing content
        std::vector<uint8_t> data;
        if (Engine::instance().fs().readFile(path.c_str(), data)) {
            sobj->internals["__fo_data"] = VMValue(std::string(data.begin(), data.end()));
        } else {
            sobj->internals["__fo_data"] = VMValue(std::string());
        }
        sobj->internals["__fo_pos"] = VMValue(0);
        sobj->internals["__fo_path"] = VMValue(path);
        return VMValue(1);
    });

    // new ActionMap() — create a new ScriptObject for ActionMap
    tsInstance->registerNative("ActionMap", [](const auto& args) -> VMValue {
        static int mapCount = 0;
        std::string name;
        if (!args.empty()) {
            name = args[0].toString();
        } else {
            name = "ActionMap_" + std::to_string(mapCount++);
        }
        // Create the object if it doesn't exist
        auto& engine = ScriptEngine::instance();
        if (!engine.findObject(name.c_str())) {
            auto* obj = new ScriptObject;
            obj->name = name;
            obj->className = "ActionMap";
            engine.addObject(obj);
        }
        return VMValue(name);
    });

    // Ensure the always-present GlobalActionMap singleton exists from the
    // start, so its binds record under "GlobalActionMap" (ActionMap::save /
    // getBinding key off the object name).
    {
        auto& engine = ScriptEngine::instance();
        if (!engine.findObject("GlobalActionMap")) {
            auto* obj = new ScriptObject;
            obj->name = "GlobalActionMap";
            obj->className = "ActionMap";
            engine.addObject(obj);
        }
        // Stock input scripts copy defaults into these maps before they
        // populate them.  They are engine singletons in Torque, not objects
        // that depend on a particular prefs file being present.
        for (const char* name : {"moveMap", "observerMap"}) {
            if (engine.findObject(name)) continue;
            auto* obj = new ScriptObject;
            obj->name = name;
            obj->className = "ActionMap";
            engine.addObject(obj);
        }
    }


    // getRecords(objName, tag) — return concatenation of all tagged fields
    tsInstance->registerNative("getRecords", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        const std::string text = args[0].toString();
        // getRecords(text, start[, end]): the newline records from start to end (default: last).
        if (args.size() < 2 || !args[1].toString().empty()) {
            const std::string second = args.size() > 1 ? args[1].toString() : "0";
            const bool numeric = !second.empty() && second.find_first_not_of("-0123456789") == std::string::npos;
            if (numeric) {
                const auto records = splitRecords(text);
                int start = std::max(0, args.size() > 1 ? args[1].toInt() : 0);
                int end = args.size() > 2 ? args[2].toInt() : -1;
                if (end < 0 || end >= (int)records.size()) end = (int)records.size() - 1;
                std::string out;
                for (int i = start; i <= end; ++i) out += (i > start ? "\n" : "") + records[i];
                return VMValue(out);
            }
        }
        // Legacy: getRecords(objName, tag) concatenates an object's tagged fields.
        std::string objName = text;
        std::string tag = args.size() > 1 ? args[1].toString() : "";
        auto* sobj = ScriptEngine::instance().findObject(objName.c_str());
        if (!sobj) return VMValue("");
        std::string result;
        for (auto& [k, v] : sobj->fields) {
            if (tag.empty() || k.find(tag) == 0) {
                if (!result.empty()) result += "\t";
                result += v.toString();
            }
        }
        return VMValue(result);
    });

    // getColumnName(objName, colIdx) — return live column name
    tsInstance->registerNative("getColumnName", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        const int index = args[1].toInt();
        if (!ctl || index < 0 || index >= (int)ctl->sbColumns.size()) return VMValue("");
        return VMValue(ctl->sbColumns[index].name);
    });

    // getColumnKey(objName, colIdx) — return the numeric key, not its header.
    tsInstance->registerNative("getColumnKey", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        const int index = args[1].toInt();
        if (!ctl || index < 0 || index >= (int)ctl->listColumns.size()) return VMValue(-1);
        return VMValue(ctl->listColumns[index].id);
    });

    // getNumColumns(objName) — return the live column count
    tsInstance->registerNative("getNumColumns", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        return VMValue(ctl ? (int32_t)ctl->sbColumns.size() : 0);
    });

    // getRowId(objName, rowIdx) — return logical row id
    tsInstance->registerNative("getRowId", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string name = args[0].toString();
        auto& g = Engine::instance().guiRenderer();
        auto* ctl = g.findControl(name);
        if (!ctl && ScriptEngine::instance().findObject(name.c_str()))
            ctl = g.soToGui(name, nullptr);
        if (!ctl || args.size() < 2) return VMValue(-1);
        int row = args[1].toInt();
        if (row >= 0 && row < (int)ctl->listRowIds.size())
            return VMValue(ctl->listRowIds[row]);
        return VMValue(-1);
    });

    tsInstance->registerNative("getRowStyle", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!ctl) return VMValue(0);
        return VMValue(atoi(ctl->fields["rowStyle" + std::to_string(args[1].toInt())].c_str()));
    });
    tsInstance->registerNative("getRowStyleById", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i)
            if (ctl->listRowIds[i] == id)
                return VMValue(atoi(ctl->fields["rowStyle" + std::to_string(i)].c_str()));
        return VMValue(0);
    });
    tsInstance->registerNative("removeRowById", [updateListContentHeight](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id = args[1].toInt();
        for (size_t i = 0; i < ctl->listRowIds.size(); ++i) {
            if (ctl->listRowIds[i] != id) continue;
            const int oldCount = (int)ctl->listRows.size();
            ctl->listRows.erase(ctl->listRows.begin() + i);
            ctl->listRowIds.erase(ctl->listRowIds.begin() + i);
            for (int row = (int)i; row < oldCount - 1; ++row) {
                for (const char* prefix : {"rowColor", "rowStyle", "rowActive"}) {
                    const std::string from = std::string(prefix) + std::to_string(row + 1);
                    const std::string to = std::string(prefix) + std::to_string(row);
                    auto value = ctl->fields.find(from);
                    if (value == ctl->fields.end()) ctl->fields.erase(to);
                    else ctl->fields[to] = value->second;
                }
            }
            ctl->fields.erase("rowColor" + std::to_string(oldCount - 1));
            ctl->fields.erase("rowStyle" + std::to_string(oldCount - 1));
            ctl->fields.erase("rowActive"+std::to_string(oldCount-1));
            if (EngineClasses::isA(ctl->className, "GuiTextListCtrl") ||
                EngineClasses::isA(ctl->className, "ShellFancyTextList")) ctl->selectedRow=-1;
            else if (ctl->selectedRow==(int)i) ctl->selectedRow=-1;
            else if (ctl->selectedRow>(int)i) --ctl->selectedRow;
            updateListContentHeight(ctl);
            return VMValue(1);
        }
        return VMValue(0);
    });
    tsInstance->registerNative("clearSelection", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString()))
            ctl->selectedRow = -1;
        return VMValue(1);
    });

    tsInstance->registerNative("isRowActive", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!ctl) return VMValue(0);
        const int id=args[1].toInt();
        int row=-1;
        for (size_t i=0;i<ctl->listRowIds.size();++i) if (ctl->listRowIds[i]==id) { row=(int)i; break; }
        if (row<0&&ctl->listRowIds.empty()) row=id;
        if (row<0) return VMValue(0);
        auto it = ctl->fields.find("rowActive" + std::to_string(row));
        return VMValue(it == ctl->fields.end() || it->second == "1" || it->second == "true");
    });

    tsInstance->registerNative("setRowActive", [](const auto& args) -> VMValue {
        if (args.size() >= 3) {
            if (auto* ctl = Engine::instance().guiRenderer().findControl(args[0].toString())) {
                const int id=args[1].toInt();
                int row=-1;
                for (size_t i=0;i<ctl->listRowIds.size();++i) if (ctl->listRowIds[i]==id) { row=(int)i; break; }
                if (row<0&&ctl->listRowIds.empty()) row=id;
                if (row>=0) {
                    const bool active=args[2].toBool();
                    ctl->fields["rowActive" + std::to_string(row)]=active?"1":"0";
                    if (!active && ctl->selectedRow==row) ctl->selectedRow=-1;
                }
            }
        }
        return VMValue(1);
    });

    // selectRowByAddress(objName, addr) — select a native browser result
    tsInstance->registerNative("selectRowByAddress", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* browser = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!browser) return VMValue(0);
        const std::string address = args[1].toString();
        for (size_t i = 0; i < browser->sbServers.size(); ++i) {
            if (browser->sbServers[i].addr.toString() == address) {
                browser->sbSelected = (int)i;
                return VMValue(1);
            }
        }
        Engine::instance().network().querySingleServer(address.c_str());
        return VMValue(1);
    });
    // findServer(objName, pattern) — select the next matching native result
    tsInstance->registerNative("findServer", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        auto* browser = Engine::instance().guiRenderer().findControl(args[0].toString());
        if (!browser) return VMValue(0);
        std::string pattern = args[1].toString();
        std::transform(pattern.begin(), pattern.end(), pattern.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        const int start = browser->sbSelected < 0 ? 0 : browser->sbSelected + 1;
        for (int offset = 0; offset < (int)browser->sbServers.size(); ++offset) {
            const int i = (start + offset) % (int)browser->sbServers.size();
            std::string haystack = browser->sbServers[i].name + " " +
                browser->sbServers[i].map + " " + browser->sbServers[i].addr.toString();
            std::transform(haystack.begin(), haystack.end(), haystack.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            if (haystack.find(pattern) != std::string::npos) {
                browser->sbSelected = i;
                return VMValue(1);
            }
        }
        return VMValue(0);
    });

    // resize(objName, x, y, w, h) — set position and extent
    tsInstance->registerNative("resize", [](const auto& args) -> VMValue {
        if (args.size() < 5) return VMValue(0);
        std::string objName = args[0].toString();
        auto* ctl = Engine::instance().guiRenderer().findControl(objName);
        if (ctl) {
            GuiRenderer::resizeControl(ctl, args[1].toInt(), args[2].toInt(),
                                       args[3].toInt(), args[4].toInt());
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name + "::onResize";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(ctl->name), VMValue(ctl->extentX), VMValue(ctl->extentY)});
            }
            return VMValue(1);
        }
        // Also set on the script object
        auto* obj = ScriptEngine::instance().findObject(objName.c_str());
        if (obj) {
            char buf[64];
            snprintf(buf, sizeof(buf), "%d %d", args[1].toInt(), args[2].toInt());
            obj->fields["position"] = VMValue(std::string(buf));
            snprintf(buf, sizeof(buf), "%d %d", args[3].toInt(), args[4].toInt());
            obj->fields["extent"] = VMValue(std::string(buf));
        }
        return VMValue(1);
    });
    tsInstance->registerNative("setPosition", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const std::string name = args[0].toString();
        Point3F missionPosition;
        if (args.size() == 2 && parseVector(args[1], missionPosition)) {
            const auto& objects = Engine::instance().game().world().objects();
            for (const auto& object : objects)
                if (object.objectName == name)
                    return VMValue(Engine::instance().game().world().setMissionObjectPosition(
                        name, missionPosition) ? 1 : 0);
        }
        auto* ctl = Engine::instance().guiRenderer().findControl(name);
        const std::string value = args.size() >= 3
            ? args[1].toString() + " " + args[2].toString() : args[1].toString();
        float x = 0, y = 0;
        if (args.size() >= 3) { x = args[1].toFloat(); y = args[2].toFloat(); }
        else sscanf(value.c_str(), "%f %f", &x, &y);
        if (ctl) GuiRenderer::resizeControl(ctl,(int)x,(int)y,(int)ctl->extentX,(int)ctl->extentY);
        if (ctl) {
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name + "::onResize";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(ctl->name), VMValue(ctl->extentX), VMValue(ctl->extentY)});
            }
        }
        if (auto* obj = ScriptEngine::instance().findObject(name.c_str()))
            obj->fields["position"] = VMValue(value);
        return VMValue(1);
    });
    tsInstance->registerNative("setRotation", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        Point3F axis;
        float angle = 0.0f;
        if (sscanf(args[1].toString().c_str(), "%f %f %f %f", &axis.x, &axis.y, &axis.z, &angle) != 4)
            return VMValue(0);
        return VMValue(Engine::instance().game().world().setMissionObjectRotation(
            args[0].toString(), axis, angle) ? 1 : 0);
    });
    tsInstance->registerNative("setScale", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        Point3F scale{0,0,0};
        const std::string scaleText=args[1].toString();
        std::sscanf(scaleText.c_str(),"%f %f %f",&scale.x,&scale.y,&scale.z);
        if (SceneObject* object=EngineObjects::get<SceneObject>(args[0].toString())) {
            object->scale[0]=scale.x; object->scale[1]=scale.y; object->scale[2]=scale.z;
            if (object->script)
                object->script->fields["scale"]=VMValue(std::to_string(scale.x)+" "+
                    std::to_string(scale.y)+" "+std::to_string(scale.z));
            if (object->script&&Engine::instance().hasGame())
                Engine::instance().game().world().setSceneObjectScale(object->script->name,scale);
            return VMValue(1);
        }
        return VMValue(Engine::instance().game().world().setMissionObjectScale(
            args[0].toString(), scale) ? 1 : 0);
    });
    tsInstance->registerNative("setExtent", [](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        const std::string name = args[0].toString();
        auto* ctl = Engine::instance().guiRenderer().findControl(name);
        const std::string value = args.size() >= 3
            ? args[1].toString() + " " + args[2].toString() : args[1].toString();
        float w = 0, h = 0;
        if (args.size() >= 3) { w = args[1].toFloat(); h = args[2].toFloat(); }
        else sscanf(value.c_str(), "%f %f", &w, &h);
        if (ctl) GuiRenderer::resizeControl(ctl,(int)ctl->posX,(int)ctl->posY,(int)w,(int)h);
        if (ctl) {
            if (auto* ts = Engine::instance().script().ts()) {
                const std::string callback = ctl->name + "::onResize";
                if (ts->hasFunction(callback))
                    ts->callFunction(callback, {VMValue(ctl->name), VMValue(ctl->extentX), VMValue(ctl->extentY)});
            }
        }
        if (auto* obj = ScriptEngine::instance().findObject(name.c_str())) {
            if (ctl) obj->fields["extent"] = VMValue(std::to_string((int)ctl->extentX)+" "+std::to_string((int)ctl->extentY));
            else obj->fields["extent"] = VMValue(value);
        }
        return VMValue(1);
    });

    // queryFavoriteServers() — probe the stock preference favorites
    tsInstance->registerNative("queryFavoriteServers", [](const auto&) -> VMValue {
        auto* ts = ScriptEngine::instance().ts();
        if (!ts) return VMValue(0);
        const int count = std::clamp(ts->getGlobal("$pref::ServerBrowser::FavoriteCount").toInt(), 0, 512);
        int queried = 0;
        for (int i = 0; i < count; ++i) {
            const std::string entry = ts->getGlobal(
                "$pref::ServerBrowser::Favorite[" + std::to_string(i) + "]").toString();
            const auto tab = entry.find('\t');
            const std::string address = tab == std::string::npos ? entry : entry.substr(tab + 1);
            if (address.empty()) continue;
            Engine::instance().network().querySingleServer(address.c_str());
            ++queried;
        }
        return VMValue(queried > 0 ? 1 : 0);
    });

    // isServerQueryActive() — expose the native query lifecycle
    tsInstance->registerNative("isServerQueryActive", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().network().isServerQueryActive() ? 1 : 0);
    });

    // getT2VersionNumber(): the targeted build identifier; the HOST tab shows "Version <build>".
    tsInstance->registerNative("getT2VersionNumber", [](const auto&) -> VMValue {
        return VMValue(std::to_string(T2Version::build()));
    });


    // alxIsEnabled() — return whether audio is initialized
    tsInstance->registerNative("alxIsEnabled", [](const auto&) -> VMValue {
        return VMValue(Engine::instance().audio().isInitialized() ? 1 : 0);
    });

    tsInstance->registerNative("connectSpectator", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string host;
        uint16_t port = T2Protocol::DEFAULT_PORT;
        if (!TorchMaster::parseAddressLine(args[0].toString(), host, port)) {
            host = args[0].toString();
            if (host.empty()) return VMValue(0);
            if (args.size() > 1 && args[1].toInt() > 0)
                port = (uint16_t)args[1].toInt();
        }
        Engine::instance().game().connectToServer(host.c_str(), port);
        return VMValue(1);
    });
    tsInstance->registerNative("watchServer", [](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        std::string host;
        uint16_t port = 0;
        if (!parseConsoleHostPort(args[0].toString(), host, port)) return VMValue(0);
        Engine::instance().game().connectToServer(host.c_str(), port);
        return VMValue(1);
    });
    tsInstance->registerNative("t2launch_joinMeshTunnel", [](const auto& args) -> VMValue {
        if (args.size() != 2) return VMValue(0);
        std::string host;
        uint16_t port = 0;
        if (!parseConsoleHostPort(args[0].toString(), host, port)) return VMValue(0);
        const std::string peer = args[1].toString();
        const std::string path = won::WonRuntime::instance().meshGameTunnel(peer, port);
        const auto separator = path.find('\t');
        if (separator == std::string::npos || path.rfind("ERR:", 0) == 0 ||
            !parseConsoleHostPort(path.substr(0, separator), host, port) || host != "127.0.0.1" ||
            (path.substr(separator+1) != "direct" && path.substr(separator+1) != "relay")) {
            Console::instance().printf(LogLevel::Warn, "Could not open mesh game tunnel: %s", path.c_str());
            return VMValue(0);
        }
        Console::instance().printf(LogLevel::Info, "Mesh game path: %s", path.c_str() + separator + 1);
        Engine::instance().game().connectToServer(host.c_str(), port, peer);
        return VMValue(1);
    });
    tsInstance->registerNative("mesh_game_tunnel_close", [](const auto& args) -> VMValue {
        return VMValue(args.size() == 1 && won::WonRuntime::instance().meshGameTunnel(args[0].toString(), 0) == "1" ? 1 : 0);
    });
    tsInstance->registerNative("watchSelectedServer", [](const auto&) -> VMValue {
        auto* browser = Engine::instance().guiRenderer().findControl("GMJ_Browser");
        if (!browser || browser->sbSelected < 0 || browser->sbSelected >= (int)browser->sbServers.size())
            return VMValue(0);
        const std::string address = browser->sbServers[browser->sbSelected].addr.toString();
        Engine::instance().game().connectToServer(
            address.substr(0, address.rfind(':')).c_str(),
            browser->sbServers[browser->sbSelected].addr.port);
        return VMValue(1);
    });

    tsInstance->registerNative("stopDemoPlayback", [](const auto&) -> VMValue {
        Engine::instance().game().stopDemoPlayback();
        return VMValue(1);
    });


    // These names are also used by GUI-specific helpers registered above.
    // Install the object-aware forms last so ordinary SimObjects never enter
    // a GUI lookup path that may not have a renderer/control tree.
    tsInstance->registerNative("getName", getObjectName);
    tsInstance->registerNative("getGroup", getGroup);
    tsInstance->registerNative("getCount", getGroupCount);
    tsInstance->registerNative("getField", getFieldString);
    tsInstance->registerNative("getFieldValue", getObjectField);
    tsInstance->registerNative("getDataField", getObjectDataField);
    tsInstance->registerNative("setField", setFieldValue);
    tsInstance->registerNative("setFieldValue", setObjectField);
    tsInstance->registerNative("setDataField", setObjectDataField);

    auto missionObject = [](const std::string& value) -> const ScriptMissionObject* {
        auto& objects = ScriptEngine::instance().missionObjects();
        if (objects.empty()) return nullptr;
        // The mission file's records stand in only where the mission did not
        // run as script: an object the mission created answers for itself.
        if (ScriptEngine::instance().findObject(value.c_str())) return nullptr;
        char* end = nullptr;
        const long id = std::strtol(value.c_str(), &end, 10);
        for (const auto& object : objects) {
            if ((end && *end == '\0' && id > 0 && object.id == id) || object.name == value)
                return &object;
        }
        return nullptr;
    };
    auto missionChildren = [missionObject](const std::string& group) {
        std::vector<const ScriptMissionObject*> children;
        const auto* parent = missionObject(group);
        const std::string parentName = parent ? parent->name : group;
        for (const auto& object : ScriptEngine::instance().missionObjects())
            if (object.parentName == parentName) children.push_back(&object);
        return children;
    };
    // SimObject::getId: mission objects, script objects, then ghosts (whose
    // handle is their id).
    tsInstance->registerNative("getId", [missionObject](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (const auto* object = missionObject(args[0].toString())) return VMValue(object->id);
        auto& engine = ScriptEngine::instance();
        if (auto* object = engine.findObject(args[0].toString().c_str())) return VMValue(engine.objectId(object));
        int id = 0;
        ScriptObjectState state;
        if (providerObjectId(args[0].toString(), id) && engine.objectState(id, state)) return VMValue(id);
        return VMValue(0);
    });
    tsInstance->registerNative("getName", [missionObject](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        if (const auto* object = missionObject(args[0].toString())) return VMValue(object->name);
        int id = 0;
        ScriptObjectState state;
        if (providerObjectId(args[0].toString(), id) && ScriptEngine::instance().objectState(id, state))
            return VMValue(state.name);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return VMValue(scriptObjectName(object));
        return VMValue("");
    });
    tsInstance->registerNative("getClassName", [missionObject](const auto& args) -> VMValue {
        if (args.empty()) return VMValue("");
        if (const auto* object = missionObject(args[0].toString())) return VMValue(object->className);
        int id = 0;
        ScriptObjectState state;
        if (providerObjectId(args[0].toString(), id) && ScriptEngine::instance().objectState(id, state))
            return VMValue(state.className);
        if (auto* object = ScriptEngine::instance().findObject(args[0].toString().c_str()))
            return VMValue(object->className);
        return VMValue("");
    });
    tsInstance->registerNative("isObject", [missionObject](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const std::string value = args[0].toString();
        if (missionObject(value) || ScriptEngine::instance().findObject(value.c_str())) return VMValue(1);
        int id = 0;
        if (providerObjectId(value, id)) {
            ScriptObjectState state;
            if (ScriptEngine::instance().objectState(id, state)) return VMValue(1);
        }
        return VMValue(0);
    });
    tsInstance->registerNative("getGroup", [missionObject, getGroup](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        const auto* object = missionObject(args[0].toString());
        if (!object) return getGroup(args);
        if (object->parentName.empty()) return VMValue(0);
        if (const auto* parent = missionObject(object->parentName)) return VMValue(parent->id);
        return VMValue(0);
    });
    tsInstance->registerNative("getCount", [missionObject, missionChildren, getGroupCount](const auto& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        if (!missionObject(args[0].toString())) return getGroupCount(args);
        return VMValue((int32_t)missionChildren(args[0].toString()).size());
    });
    auto getMissionChild = [missionObject, missionChildren, getListCtrl](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue(0);
        if (!missionObject(args[0].toString())) {
            auto& engine = ScriptEngine::instance();
            if (GuiControl* ctl = getListCtrl(args[0].toString())) {
                const int index = args[1].toInt();
                if (ctl->className == "GuiTreeView") {
                    for (const auto& item : ctl->treeItems)
                        if (item.parent == index) return VMValue(item.id);
                    return VMValue(0);
                }
                if (index >= 0 && index < (int)ctl->children.size())
                    return VMValue(ctl->children[index]->name);
                return VMValue("");
            }
            auto* group = engine.findObject(args[0].toString().c_str());
            if (!group) return VMValue(0);
            const std::string key = group->internals["__child" + std::to_string(args[1].toInt())].toString();
            if (auto* child = engine.findObject(key.c_str())) return VMValue(engine.objectId(child));
            return VMValue(0);
        }
        const int index = args[1].toInt();
        const auto children = missionChildren(args[0].toString());
        return index >= 0 && index < (int)children.size() ? VMValue(children[index]->id) : VMValue(0);
    };
    tsInstance->registerNative("getObject", getMissionChild);
    tsInstance->registerNative("getChild", getMissionChild);
    auto sibling = [missionObject](const auto& args, int direction) -> VMValue {
        if (args.empty()) return VMValue(0);
        const auto* object = missionObject(args[0].toString());
        if (!object) return VMValue(0);
        std::vector<const ScriptMissionObject*> siblings;
        for (const auto& candidate : ScriptEngine::instance().missionObjects())
            if (candidate.parentName == object->parentName) siblings.push_back(&candidate);
        for (size_t i = 0; i < siblings.size(); ++i)
            if (siblings[i] == object) {
                const int next = (int)i + direction;
                return next >= 0 && next < (int)siblings.size() ? VMValue(siblings[next]->id) : VMValue(0);
            }
        return VMValue(0);
    };
    tsInstance->registerNative("nextObject", [sibling](const auto& args) { return sibling(args, 1); });
    tsInstance->registerNative("prevObject", [sibling](const auto& args) { return sibling(args, -1); });
    tsInstance->registerNative("previousObject", [sibling](const auto& args) { return sibling(args, -1); });
    tsInstance->registerNative("getFieldValue", [missionObject, getObjectField](const auto& args) -> VMValue {
        if (args.size() < 2) return VMValue("");
        const auto* object = missionObject(args[0].toString());
        if (!object) return getObjectField(args);
        for (const auto& [name, value] : object->fields)
            if (sameFieldName(name, args[1].toString())) return value;
        return VMValue("");
    });

    registerSimNatives(*tsInstance);
    registerConsoleExtras(*tsInstance);
    ensureEngineGroups();

    // Copy all TS-registered natives to DSO VM so DSO functions can find them
    for (auto& entry : tsInstance->getNatives()) {
        vmInstance->registerNativeFunction(entry.first.c_str(), entry.second);
    }
    Console::instance().printf(LogLevel::Info, "ScriptEngine initialized with %zu native functions + DTS support", 12);
    return true;
}

void ScriptEngine::shutdown() {
    // Use the same lifecycle path as an explicit delete.  This keeps
    // onRemove/delete-notify callbacks and object-owned schedules consistent
    // during both mission teardown and process shutdown.
    std::vector<std::string> names;
    names.reserve(objects.size());
    for (const auto& [name, obj] : objects)
        if (obj) names.push_back(name);
    std::sort(names.begin(), names.end());
    for (const auto& name : names) deleteScriptObject(name);
    objects.clear();
    objectsById.clear();
    nextDatablockObjectId_ = 3;
    nextDynamicObjectId_ = 2051;
    if (tsInstance) tsInstance->clearScheduledEvents();
    missionObjects_.clear();
    missionObjectsWorldBacked_ = false;
    s_terraformerStates.clear();
    s_terrainEditorHistory.clear();
    s_fileObjectStates.clear();
    for (auto& [key,state]:s_tcpObjectStates) {
        (void)key;
        if (state.socket>=0) torch_close_socket(state.socket);
        if (state.listener>=0) torch_close_socket(state.listener);
    }
    s_tcpObjectStates.clear();
    delete tsInstance;
    tsInstance = nullptr;
    delete vmInstance;
    vmInstance = nullptr;
}

void ScriptEngine::setMissionObjects(std::vector<ScriptMissionObject> objects, bool worldBacked) {
    missionObjects_ = std::move(objects);
    missionObjectsWorldBacked_ = worldBacked;
    // Mission objects share the dynamic SimObject id range.
    for (auto& object : missionObjects_)
        object.id = allocateObjectId(false);
}

int ScriptEngine::addMissionObjectRecord(ScriptMissionObject object) {
    if (!missionObjectsWorldBacked_ || object.name.empty() || findObject(object.name.c_str())) return 0;
    const std::string wanted=lowerName(object.name);
    for (const auto& existing:missionObjects_)
        if (lowerName(existing.name)==wanted) return 0;
    object.id=allocateObjectId(false);
    const int id=object.id;
    missionObjects_.push_back(std::move(object));
    return id;
}

bool ScriptEngine::removeMissionObjectRecord(const std::string& name) {
    const std::string wanted=lowerName(name);
    const auto it=std::find_if(missionObjects_.begin(),missionObjects_.end(),
        [&](const ScriptMissionObject& object) { return lowerName(object.name)==wanted; });
    if (it==missionObjects_.end()) return false;
    missionObjects_.erase(it);
    return true;
}

void ScriptEngine::clearMissionObjects() {
    missionObjects_.clear();
    missionObjectsWorldBacked_ = false;
}

void ScriptEngine::cancelMissionEvents() {
    if (!tsInstance) return;
    for (const auto& object : missionObjects_)
        tsInstance->cancelEventsForObject(object.name);
}

void ScriptEngine::processNetworkObjects() {
    if (!tsInstance||(s_tcpObjectStates.empty()&&s_httpObjectRequests.empty())) return;
    auto call=[this](const std::string& object,const std::string& method,const std::vector<VMValue>& args={}) {
        tsInstance->callObjectMethod(object,method,args);
    };
    std::vector<std::string> httpKeys;
    httpKeys.reserve(s_httpObjectRequests.size());
    for (const auto& [key,state]:s_httpObjectRequests) { (void)state; httpKeys.push_back(key); }
    for (const auto& key:httpKeys) {
        auto it=s_httpObjectRequests.find(key);
        if (it==s_httpObjectRequests.end()||
            it->second.response.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready) continue;
        const std::string object=it->second.object;
        HttpRequestResult response=it->second.response.get();
        s_httpObjectRequests.erase(it);
        if (!findObject(object.c_str())) continue;
        if (response.result!=CURLE_OK) {
            call(object,"onConnectFailed");
            continue;
        }
        call(object,"onConnected");
        for (const auto& line:response.lines) {
            if (!findObject(object.c_str())) break;
            call(object,"onLine",{VMValue(line)});
        }
        if (findObject(object.c_str())) call(object,"onDisconnect");
    }
    std::vector<std::string> keys;
    keys.reserve(s_tcpObjectStates.size());
    for (const auto& [key,state]:s_tcpObjectStates) { (void)state; keys.push_back(key); }
    for (const auto& key:keys) {
        auto it=s_tcpObjectStates.find(key);
        if (it==s_tcpObjectStates.end()) continue;
        if (it->second.resolver.valid()) {
            if (it->second.resolver.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready) continue;
            TcpResolveResult resolved=it->second.resolver.get();
            if (resolved.error!=0||resolved.addresses.empty()) {
                s_tcpObjectStates.erase(it);
                if (ScriptObject* object=findObject(key.c_str())) {
                    call(object->name,"onDNSFailed");
                    call(object->name,"onConnectFailed");
                }
                continue;
            }
            it->second.resolvedAddresses=std::move(resolved.addresses);
            const TcpConnectAttempt attempt=beginNextTcpConnection(it->second);
            if (attempt==TcpConnectAttempt::Failed) {
                s_tcpObjectStates.erase(it);
                if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnectFailed");
                continue;
            }
            if (attempt==TcpConnectAttempt::Connected) {
                if (!flushNativeTcp(it->second)) {
                    torch_close_socket(it->second.socket);
                    s_tcpObjectStates.erase(it);
                    if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnectFailed");
                    continue;
                }
                if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnected");
            }
        }
        it=s_tcpObjectStates.find(key);
        if (it==s_tcpObjectStates.end()) continue;
        if (it->second.connecting&&it->second.socket>=0) {
            pollfd connecting{it->second.socket,(short)(POLLOUT|POLLERR|POLLHUP),0};
            if (::poll(&connecting,1,0)<=0) continue;
            int socketError=0; socklen_t errorSize=sizeof(socketError);
            if (torch_getsockopt(it->second.socket,SOL_SOCKET,SO_ERROR,&socketError,&errorSize)<0||socketError!=0) {
                torch_close_socket(it->second.socket);
                it->second.socket=-1;
                it->second.connecting=false;
                const TcpConnectAttempt retry=beginNextTcpConnection(it->second);
                if (retry==TcpConnectAttempt::Failed) {
                    s_tcpObjectStates.erase(it);
                    if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnectFailed");
                    continue;
                }
                if (retry==TcpConnectAttempt::Connecting) continue;
                if (!flushNativeTcp(it->second)) {
                    torch_close_socket(it->second.socket);
                    s_tcpObjectStates.erase(it);
                    if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnectFailed");
                    continue;
                }
                if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnected");
            } else {
                it->second.connecting=false;
                it->second.connected=true;
                if (!flushNativeTcp(it->second)) {
                    torch_close_socket(it->second.socket);
                    s_tcpObjectStates.erase(it);
                    if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnectFailed");
                    continue;
                }
                if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnected");
            }
        }
        it=s_tcpObjectStates.find(key);
        if (it==s_tcpObjectStates.end()) continue;
        if (it->second.listener>=0&&it->second.socket<0) {
            pollfd listener{it->second.listener,POLLIN,0};
            if (::poll(&listener,1,0)>0&&(listener.revents&POLLIN)) {
                sockaddr_storage address{}; socklen_t length=sizeof(address);
                const int accepted=torch_accept(it->second.listener,(sockaddr*)&address,&length);
                if (accepted>=0) {
                    const int flags=torch_socket_fcntl(accepted,F_GETFL,0); torch_socket_fcntl(accepted,F_SETFL,flags|O_NONBLOCK);
                    it->second.socket=accepted; it->second.connected=true; it->second.pending.clear();
                    if (ScriptObject* object=findObject(key.c_str())) call(object->name,"onConnect");
                }
            }
        }
        it=s_tcpObjectStates.find(key);
        if (it==s_tcpObjectStates.end()||it->second.socket<0) continue;
        short events=(short)(POLLIN|POLLHUP|POLLERR);
        if (!it->second.outgoing.empty()) events|=POLLOUT;
        pollfd socket{it->second.socket,events,0};
        if (::poll(&socket,1,0)<=0) continue;
        bool disconnected=false;
        if ((socket.revents&POLLOUT)&&!flushNativeTcp(it->second)) disconnected=true;
        if (disconnected) {
            // Let the common teardown below close the socket and dispatch onDisconnect.
        } else
        while (true) {
            char buffer[4096];
            const ssize_t amount=torch_recv(it->second.socket,buffer,sizeof(buffer),0);
            if (amount>0) {
                it->second.pending.append(buffer,(size_t)amount);
                if (it->second.pending.size()>1024u*1024u) { disconnected=true; break; }
                size_t newline=0;
                while ((newline=it->second.pending.find('\n'))!=std::string::npos) {
                    std::string line=it->second.pending.substr(0,newline);
                    it->second.pending.erase(0,newline+1);
                    if (!line.empty()&&line.back()=='\r') line.pop_back();
                    ScriptObject* object=findObject(key.c_str());
                    if (object) call(object->name,"onLine",{VMValue(line)});
                    it=s_tcpObjectStates.find(key);
                    if (it==s_tcpObjectStates.end()||it->second.socket<0) break;
                }
                it=s_tcpObjectStates.find(key);
                if (it==s_tcpObjectStates.end()||it->second.socket<0) break;
                continue;
            }
            if (amount==0) disconnected=true;
            else if (errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR) disconnected=true;
            break;
        }
        if (it==s_tcpObjectStates.end()) continue;
        if (disconnected||(socket.revents&(POLLHUP|POLLERR|POLLNVAL))) {
            const std::string objectName=findObject(key.c_str())?findObject(key.c_str())->name:key;
            if (it->second.socket>=0) torch_close_socket(it->second.socket);
            it->second.socket=-1; it->second.connected=false; it->second.pending.clear(); it->second.outgoing.clear();
            if (it->second.listener<0) s_tcpObjectStates.erase(it);
            call(objectName,"onDisconnect");
        }
    }
}

void ScriptEngine::dispatchMissionObjectRemovalCallbacks() {
    if (!tsInstance) return;
    std::set<std::string> dispatched;
    auto dispatch = [&](const std::string& name) {
        if (!dispatched.insert(name).second) return;
        const auto it = std::find_if(missionObjects_.begin(), missionObjects_.end(),
            [&](const ScriptMissionObject& object) { return object.name == name; });
        if (it == missionObjects_.end()) return;
        const std::string callback = it->className + "::onRemove";
        if (tsInstance->hasFunction(callback)) tsInstance->callFunction(callback, {VMValue(name)});
    };
    for (const auto& object : missionObjects_)
        if (object.parentName.empty())
            for (const auto& name : missionDeletionOrder(object.name)) dispatch(name);
    for (const auto& object : missionObjects_)
        dispatch(object.name);
}

std::vector<std::string> ScriptEngine::missionDeletionOrder(const std::string& name) const {
    std::string resolved = name;
    char* end = nullptr;
    const long id = std::strtol(name.c_str(), &end, 10);
    if (end && *end == '\0' && id > 0) {
        for (const auto& object : missionObjects_)
            if (object.id == id) { resolved = object.name; break; }
    }
    std::vector<std::string> result;
    std::set<std::string> visited;
    std::function<void(const std::string&)> visit = [&](const std::string& parent) {
        if (!visited.insert(parent).second) return;
        for (const auto& object : missionObjects_)
            if (object.parentName == parent) visit(object.name);
        result.push_back(parent);
    };
    for (const auto& object : missionObjects_) {
        if (object.name == resolved) {
            visit(resolved);
            break;
        }
    }
    return result;
}

void ScriptEngine::removeMissionObjects(const std::vector<std::string>& names) {
    std::set<std::string> removed(names.begin(), names.end());
    missionObjects_.erase(std::remove_if(missionObjects_.begin(), missionObjects_.end(),
        [&removed](const ScriptMissionObject& object) { return removed.count(object.name) != 0; }),
        missionObjects_.end());
}

void ScriptEngine::registerFunction(const char* name, NativeFunc fn) {
    if (vmInstance) vmInstance->registerNativeFunction(name, std::move(fn));
}

// A numeric object handle ("1027"); Torque object names never start with
// a digit.
static bool parseObjectId(const std::string& handle, int& id) {
    if (handle.empty() || handle.size() > 10) return false;
    for (char c : handle)
        if (c < '0' || c > '9') return false;
    const long value = std::strtol(handle.c_str(), nullptr, 10);
    if (value <= 0 || value > std::numeric_limits<int>::max()) return false;
    id = (int)value;
    return true;
}

int ScriptEngine::allocateObjectId(bool datablock) {
    int& next = datablock ? nextDatablockObjectId_ : nextDynamicObjectId_;
    while (objectsById.count(next)) ++next;
    return next++;
}

int ScriptEngine::objectId(ScriptObject* object) {
    if (!object) return 0;
    if (object->id == 0) object->id = allocateObjectId(false);
    objectsById[object->id] = object;
    return object->id;
}

void ScriptEngine::assignDatablockId(ScriptObject* object) {
    if (!object || object->id != 0) return;
    object->id = allocateObjectId(true);
    objectsById[object->id] = object;
}

void ScriptEngine::ensureEngineGroups() {
    for (const char* name : {"ClientGroup", "DataBlockGroup"}) {
        if (findObject(name)) continue;
        auto* group = new ScriptObject;
        group->name = name;
        group->className = "SimGroup";
        addObject(group);
        if (tsInstance) tsInstance->setGlobal(name, VMValue(name));
    }
}

ScriptObject* ScriptEngine::createEngineObject(const std::string& className, const std::string& name) {
    auto* object = new ScriptObject;
    object->className = className;
    object->name = name;
    addObject(object);
    if (tsInstance && !name.empty()) tsInstance->setGlobal(name, VMValue(name));
    objectAdded(object);
    return object;
}

void ScriptEngine::registerDataBlock(ScriptObject* object) {
    if (!object || object->internals.count("__datablockKey")) return;
    object->internals["__datablock"] = VMValue(1);
    // GameBaseData::onAdd: a className not given is the C++ class name.
    if (EngineClasses::isA(object->className, "GameBaseData")) {
        const VMValue* value = findObjectField(object, "className");
        if (!value || value->toString().empty()) object->fields["className"] = VMValue(object->className);
    }
    // A datablock declared with 'datablock' has an id in the datablock
    // range and joins DataBlockGroup (SimDataBlock::onAdd); one made with
    // 'new' (commanderMap.cs's CommanderIconData) keeps its dynamic id and
    // stays out of the group, so deleteDataBlocks leaves it alone.
    const bool dynamic = object->id > 2050;
    if (object->id < 3) {
        // The registry key is the id: a registered object moves with it.
        const bool registered = object->id && objects.count(std::to_string(object->id)) &&
                                objects[std::to_string(object->id)] == object;
        if (registered) removeObject(object);
        else if (object->id) objectsById.erase(object->id);
        object->id = 0;
        object->id = allocateObjectId(true);
        objectsById[object->id] = object;
        if (registered) addObject(object);
    }
    // SimDataBlock::onAdd takes sNextModifiedKey after onStaticModified has
    // bumped it for the static fields the datablock set, so a datablock's
    // key is above a connection's initial 0.
    object->internals["__datablockKey"] = VMValue(++nextDataBlockModifiedKey_);
    if (dynamic) return;
    ensureEngineGroups();
    if (ScriptObject* group = findObject("DataBlockGroup")) addToSet(group, object);
}

ScriptObject* ScriptEngine::findDataBlock(const std::string& name) const {
    auto named = nameDictionary_.find(lowerName(name));
    if (named == nameDictionary_.end()) return nullptr;
    for (auto it = named->second.rbegin(); it != named->second.rend(); ++it)
        if ((*it)->internals.count("__datablockKey")) return *it;
    return nullptr;
}

void ScriptEngine::dataBlockModified(ScriptObject* object) {
    if (object && object->internals.count("__datablockKey"))
        object->internals["__datablockKey"] = VMValue(++nextDataBlockModifiedKey_);
}

void ScriptEngine::deleteDataBlocks() {
    ScriptObject* group = findObject("DataBlockGroup");
    if (group) {
        std::vector<std::string> members;
        const int count = group->internals["__childCount"].toInt();
        for (int i = 0; i < count; ++i) members.push_back(group->internals["__child" + std::to_string(i)].toString());
        for (auto it = members.rbegin(); it != members.rend(); ++it) deleteScriptObject(*it);
    }
    nextDatablockObjectId_ = 3;
    nextDataBlockModifiedKey_ = 0;
}

void ScriptEngine::forgetObject(ScriptObject* object) {
    if (!object || object->id == 0) return;
    auto it = objectsById.find(object->id);
    if (it != objectsById.end() && it->second == object) objectsById.erase(it);
}

std::string ScriptEngine::objectKey(ScriptObject* object) {
    if (!object) return {};
    return std::to_string(objectId(object));
}

std::string ScriptEngine::nameOrId(const std::string& handle) {
    ScriptObject* object = findObject(handle.c_str());
    if (!object) return handle;
    return object->name.empty() ? std::to_string(objectId(object)) : object->name;
}

std::string ScriptEngine::canonicalName(const std::string& handle) {
    ScriptObject* object = findObject(handle.c_str());
    return object ? objectKey(object) : handle;
}

void ScriptEngine::addObject(ScriptObject* object) {
    if (!object) return;
    const std::string key = objectKey(object);
    auto existing = objects.find(key);
    if (existing != objects.end() && existing->second == object) return;
    objects[key] = object;
    ++objectTreeRevision;
    if (!object->name.empty()) {
        auto& taken = nameDictionary_[lowerName(object->name)];
        taken.erase(std::remove(taken.begin(), taken.end(), object), taken.end());
        taken.push_back(object);
    }
}

void ScriptEngine::removeObject(ScriptObject* object) {
    if (!object) return;
    auto it = objects.find(std::to_string(object->id));
    if (it != objects.end() && it->second == object) {
        objects.erase(it);
        ++objectTreeRevision;
    }
    if (!object->name.empty()) {
        auto named = nameDictionary_.find(lowerName(object->name));
        if (named != nameDictionary_.end()) {
            auto& taken = named->second;
            taken.erase(std::remove(taken.begin(), taken.end(), object), taken.end());
            if (taken.empty()) nameDictionary_.erase(named);
        }
    }
    forgetObject(object);
}

void ScriptEngine::setObjectName(ScriptObject* object, const std::string& name) {
    if (!object) return;
    const bool registered = objects.count(std::to_string(object->id)) != 0;
    if (registered && !object->name.empty()) {
        auto named = nameDictionary_.find(lowerName(object->name));
        if (named != nameDictionary_.end()) {
            auto& taken = named->second;
            taken.erase(std::remove(taken.begin(), taken.end(), object), taken.end());
            if (taken.empty()) nameDictionary_.erase(named);
        }
    }
    object->name = name;
    ++objectTreeRevision;
    if (registered && !name.empty()) nameDictionary_[lowerName(name)].push_back(object);
}

ScriptObject* ScriptEngine::findObjectByName(const std::string& name) const {
    auto named = nameDictionary_.find(lowerName(name));
    return named == nameDictionary_.end() || named->second.empty() ? nullptr : named->second.back();
}

std::vector<std::string> ScriptEngine::objectNamespaces(ScriptObject* object) {
    // Namespace linking: a datablock links name -> className -> its C++
    // class (GameBaseData::onAdd); a ScriptObject links class -> superClass
    // (ScriptObject::onAdd); every object ends in its C++ class chain.
    std::vector<std::string> spaces;
    if (!object) return spaces;
    auto add = [&](const std::string& space) {
        if (space.empty()) return;
        for (const auto& existing : spaces)
            if (strcasecmp(existing.c_str(), space.c_str()) == 0) return;
        spaces.push_back(space);
    };
    if (!scriptObjectName(object).empty()) add(object->name);
    // An engine object linked under a name it is not registered by (an
    // AITask: every bot's task of a kind shares the kind's namespace).
    if (const auto linked = object->internals.find("__namespace"); linked != object->internals.end())
        add(linked->second.toString());
    const auto marker = object->internals.find("__datablock");
    const bool datablock = marker != object->internals.end() && marker->second.toBool();
    if (datablock) {
        if (const auto* value = findObjectField(object, "className")) add(value->toString());
    }
    for (const char* field : {"class", "superClass"})
        if (const auto* value = findObjectField(object, field)) add(value->toString());
    if (!object->className.empty())
        for (const auto& space : EngineClasses::chain(object->className)) add(space);
    return spaces;
}

ScriptObject* ScriptEngine::findObject(const char* name) {
    // An empty reference never names an object (anonymous objects must not
    // answer to "").
    if (!name || !*name) return nullptr;
    // Sim::findObject paths: "Name/child/...", "<id>/child", "/Root/..."; each
    // segment names a member of the set before it.
    if (std::strchr(name, '/')) {
        const std::string path(name);
        size_t pos = path[0] == '/' ? 1 : 0;
        size_t slash = path.find('/', pos);
        ScriptObject* current = findObject(path.substr(pos, slash - pos).c_str());
        while (current && slash != std::string::npos) {
            pos = slash + 1;
            slash = path.find('/', pos);
            const std::string segment = path.substr(pos, slash - pos);
            ScriptObject* next = nullptr;
            auto countIt = current->internals.find("__childCount");
            const int count = countIt == current->internals.end() ? 0 : countIt->second.toInt();
            for (int i = 0; i < count && !next; ++i) {
                auto child = current->internals.find("__child" + std::to_string(i));
                if (child == current->internals.end()) continue;
                ScriptObject* member = findObject(child->second.toString().c_str());
                if (member && !member->name.empty() && strcasecmp(member->name.c_str(), segment.c_str()) == 0)
                    next = member;
            }
            current = next;
        }
        return current;
    }
    // A reference starting with a digit is an id: dAtoi of the whole
    // string, so a raycast result ("<id> x y z nx ny nz") names its object.
    if (*name >= '0' && *name <= '9') {
        auto byId = objectsById.find(std::atoi(name));
        return byId != objectsById.end() ? byId->second : nullptr;
    }
    return findObjectByName(name);
}

void ScriptEngine::executeString(const char* script) {
    if (tsInstance) {
        tsInstance->execute(script);
    } else {
        Console::instance().execute(script);
    }
}

void ScriptEngine::executeFile(const char* path) {
    if (tsInstance) {
        tsInstance->executeFile(path);
    } else {
        Console::instance().executeFile(path);
    }
}

bool makeActionBind(const std::vector<VMValue>& args, size_t start, ActionBinding& bind) {
    bind = ActionBinding{};
    bind.cmdOn = args.back().toString();
    const size_t argc = args.size() - start;
    if (argc == 3) return true;
    // We have the following: "[DSIR]" [deadZone] [scale]
    const std::string spec = args[start + 2].toString();
    for (char c : spec) {
        switch (c) {
        case 'r': case 'R': case 's': case 'S': bind.flags |= ActionBinding::HasScale; break;
        case 'd': case 'D': bind.flags |= ActionBinding::HasDeadZone; break;
        case 'i': case 'I': bind.flags |= ActionBinding::Inverted; break;
        default: break;
        }
    }
    size_t cur = 3;
    if (bind.flags & ActionBinding::HasDeadZone) {
        if (cur < argc) std::sscanf(args[start + cur].toString().c_str(), "%f %f", &bind.deadZoneBegin, &bind.deadZoneEnd);
        cur++;
    }
    if (bind.flags & ActionBinding::HasScale) {
        if (cur < argc) bind.scaleFactor = (float)std::atof(args[start + cur].toString().c_str());
        cur++;
    }
    if (cur != argc - 1) {
        Console::instance().printf(LogLevel::Info, "Improperly specified bind for key: %s", spec.c_str());
        return false;
    }
    return true;
}
