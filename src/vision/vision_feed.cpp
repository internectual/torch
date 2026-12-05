#include "vision/vision_feed.h"
#include "game/demo_text.h"
#include "vision/vision_json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace Vision {

namespace {

void header(Json& j, const Frame& f, const char* kind, double t) {
    j.key("v").integer(1);
    j.key("src").str("server");
    j.key("id").str(f.id);
    j.key("kind").str(kind);
    j.key("t").time(t);
}

int parseInt(const std::string& s, int fallback = 0) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const long v = strtol(s.c_str(), &end, 10);
    return end == s.c_str() ? fallback : (int)v;
}

// The engine expands a tagged network string to "\x01<tag id> <text>" ("\x0190 MsgCTFFlagTaken").
std::string untag(const std::string& s) {
    if (s.empty() || s[0] != '\x01') return s;
    size_t i = 1;
    while (i < s.size() && std::isdigit((unsigned char)s[i])) ++i;
    return i > 1 && i < s.size() && s[i] == ' ' ? s.substr(i + 1) : s.substr(1);
}

bool allDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// "0" or "" stand for "nobody" in the stock flag messages.
std::string person(const std::string& s) { return s == "0" ? std::string() : s; }

} // namespace

std::string plainName(const std::string& s) {
    std::string out;
    for (unsigned char c : s)
        if (c >= 0x20 && c != 0x7f) out += (char)c;
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string mapKey(const std::string& mission) {
    std::string out = mission;
    for (auto& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

std::string helloJson(const Frame& f, double t) {
    Json j;
    j.beginObject();
    header(j, f, "hello", t);
    j.key("role").str("server");
    j.key("name").str(f.name.empty() ? std::string("Torch") : f.name);
    j.key("map").str(f.map);
    j.key("gametype").str(f.gametype);
    j.key("boot").str(f.boot);
    if (!f.address.empty()) j.key("address").str(f.address);
    j.key("players").integer((int64_t)std::count_if(f.players.begin(), f.players.end(),
                                                    [](const Player& p) { return !p.observer; }));
    j.key("host_info").str(f.replay ? "Recording played by Torch" : "As seen by the Torch client");
    j.endObject();
    return j.text();
}

std::string stateJson(const Frame& f, double t) {
    Json j;
    j.beginObject();
    header(j, f, "state", t);
    j.key("boot").str(f.boot);
    j.key("map").str(f.map);
    j.key("gametype").str(f.gametype);
    if (f.pingMs >= 0) j.key("ping_ms").integer(f.pingMs);
    j.key("viewers").beginArray();
    for (const Player& p : f.players) {
        j.beginObject();
        j.key("name").str(p.name);
        j.key("team").integer(p.team);
        if (p.hasPos) j.key("pos").vec3(p.pos[0], p.pos[1], p.pos[2]);
        if (p.hasYaw) j.key("yaw").num(p.yaw);
        j.key("speed").num(p.speed);
        j.key("health").num(p.health);
        j.key("energy").num(p.energy);
        j.key("dead").boolean(p.dead);
        if (p.observer) j.key("observer").boolean(true);
        if (p.hasScore) j.key("score").integer(p.score);
        if (p.hasStats) {
            j.key("kills").integer(p.kills);
            j.key("deaths").integer(p.deaths);
        }
        if (p.ping >= 0) j.key("ping").integer(p.ping);
        if (p.controlled) j.key("controlled").boolean(true);
        if (p.outOfScope) j.key("out_of_scope").boolean(true);
        j.endObject();
    }
    j.endArray();
    j.key("flags").beginArray();
    for (const Flag& fl : f.flags) {
        j.beginObject();
        j.key("team").integer(fl.team);
        j.key("status").str(fl.status);
        if (!fl.carrier.empty()) j.key("carrier").str(fl.carrier);
        if (fl.hasPos) j.key("pos").vec3(fl.pos[0], fl.pos[1], fl.pos[2]);
        j.endObject();
    }
    j.endArray();
    j.key("objects").beginArray();
    for (const WorldObject& o : f.objects) {
        j.beginObject();
        j.key("id").integer(o.id);
        j.key("kind").str(o.kind);
        j.key("team").integer(o.team);
        j.key("pos").vec3(o.pos[0], o.pos[1], o.pos[2]);
        j.key("destroyed").boolean(o.destroyed);
        j.endObject();
    }
    j.endArray();
    if (f.hasTeamScores) {
        j.key("team_scores").beginArray().integer(f.teamScores[0]).integer(f.teamScores[1]).endArray();
        if (!f.teamNames[0].empty() || !f.teamNames[1].empty())
            j.key("team_names").beginArray().str(f.teamNames[0]).str(f.teamNames[1]).endArray();
    }
    j.key("match").beginObject();
    if (f.limit > 0) j.key("limit").integer(f.limit);
    j.key("over").boolean(f.matchOver);
    j.endObject();
    if (f.area.valid) {
        j.key("area").beginObject();
        j.key("x").num(f.area.x);
        j.key("y").num(f.area.y);
        j.key("w").num(f.area.w);
        j.key("h").num(f.area.h);
        j.key("ceiling").num(f.area.ceiling);
        j.key("ceiling_range").num(f.area.range);
        j.endObject();
    }
    if (f.replay) {
        j.key("replay").beginObject();
        j.key("recording").str(f.recording);
        j.key("cycle").integer(0);
        j.key("status").str("playing");
        j.key("time").num(f.replayTime);
        j.key("duration").num(f.replayTotal);
        j.endObject();
    }
    j.endObject();
    return j.text();
}

std::string eventJson(const Frame& f, const Event& e, const double* pos, double t) {
    Json j;
    j.beginObject();
    header(j, f, "event", t);
    j.key("event").str(e.event);
    j.key("who").str(e.who);
    if (pos) j.key("pos").vec3(pos[0], pos[1], pos[2]);
    j.key("text").str(e.text);
    if (e.event == "kill") {
        j.key("killer").str(e.killer);
        j.key("victim").str(e.victim);
        j.key("weapon").str(e.weapon);
        j.key("damage_type").str(e.damageType);
    }
    if (e.team) j.key("team").integer(e.team);
    j.endObject();
    return j.text();
}

std::string chatJson(const Frame& f, const Chat& c, double t) {
    Json j;
    j.beginObject();
    header(j, f, "chat", t);
    j.key("channel").str(c.channel);
    j.key("from").str(c.from);
    j.key("team").integer(c.team);
    j.key("text").str(c.text);
    j.endObject();
    return j.text();
}

// ---- Messages ----------------------------------------------------------

void Messages::reset() {
    tallies.clear();
    scores[0] = scores[1] = 0;
    names[0].clear();
    names[1].clear();
    haveScores = false;
    over = false;
    flagNotes[0] = flagNotes[1] = FlagNote{};
}

Messages::Tally& Messages::tally(const std::string& name) {
    for (auto& t : tallies)
        if (t.first == name) return t.second;
    tallies.emplace_back(name, Tally{});
    return tallies.back().second;
}

bool Messages::kills(const std::string& name, int& k, int& d) const {
    for (const auto& t : tallies)
        if (t.first == name) { k = t.second.kills; d = t.second.deaths; return true; }
    return false;
}

void Messages::command(const std::vector<std::string>& rawIn, std::vector<Event>& events,
                       std::vector<Chat>& chat) {
    if (rawIn.empty()) return;
    std::vector<std::string> raw = rawIn;
    for (size_t i = 1; i < raw.size(); ++i) raw[i] = untag(raw[i]);
    const std::string& cmd = raw[0];
    if (cmd == "MissionEnd") {
        over = true;
        Event e;
        e.event = "match-over";
        e.text = "Match over";
        events.push_back(e);
        return;
    }
    if (cmd == "ChatMessage") {
        if (raw.size() < 5) return;
        std::vector<std::string> values(raw.begin() + std::min<size_t>(5, raw.size()), raw.end());
        for (auto& v : values) v = plainName(v);
        Chat c;
        c.text = formatDemoRemoteText(raw[4], values);
        if (c.text.empty()) return;
        // Stock templates read "%1: %2" with the sender's name first.
        c.from = values.empty() ? std::string() : values[0];
        if (c.from.empty() || c.text.find(c.from) == std::string::npos) c.from = raw[1];
        chat.push_back(std::move(c));
        return;
    }
    if (cmd != "ServerMessage" || raw.size() < 3) return;
    const std::string& type = raw[1];
    std::vector<std::string> values(raw.begin() + 3, raw.end());
    for (auto& v : values) v = plainName(v);
    auto a = [&](size_t n) -> std::string { return n >= 1 && n <= values.size() ? values[n - 1] : std::string(); };
    const std::string text = formatDemoRemoteText(raw[2], values);

    // defaultGame.cs displayDeathMessages: msg*Kill/Suicide/Crash... with %1 victim, %4 killer
    // (empty for the world), %7 the damage type id and, on some builds, %8 its text.
    const bool deathMessage = (startsWith(type, "msg") || startsWith(type, "Msg")) && values.size() >= 7 &&
                              allDigits(a(7)) && !a(1).empty();
    if (deathMessage) {
        Event e;
        e.event = "kill";
        e.victim = a(1);
        e.killer = a(4) == e.victim ? std::string() : a(4);
        e.damageType = a(7);
        e.weapon = a(8);
        e.who = e.killer.empty() ? e.victim : e.killer;
        e.text = !text.empty() ? text : e.killer.empty() ? e.victim + " died" : e.killer + " killed " + e.victim;
        if (!e.victim.empty()) tally(e.victim).deaths++;
        if (!e.killer.empty()) tally(e.killer).kills++;
        events.push_back(std::move(e));
        return;
    }
    if (type == "MsgCTFFlagTaken" || type == "MsgCTFFlagDropped" || type == "MsgCTFFlagCapped" ||
        type == "MsgCTFFlagReturned") {
        Event e;
        e.who = person(a(1));
        e.text = text;
        const int flagTeam = parseInt(a(3));
        e.team = flagTeam;
        FlagNote* note = flagTeam >= 1 && flagTeam <= 2 ? &flagNotes[flagTeam - 1] : nullptr;
        if (type == "MsgCTFFlagTaken") {
            e.event = "take";
            if (note) *note = {"carried", e.who};
        } else if (type == "MsgCTFFlagDropped") {
            e.event = "drop";
            if (note) *note = {"dropped", ""};
        } else if (type == "MsgCTFFlagCapped") {
            e.event = "capture";
            if (note) *note = {"home", ""};
        } else {
            e.event = "return";
            if (note) *note = {"home", ""};
        }
        events.push_back(std::move(e));
        return;
    }
    if (type == "MsgTeamScoreIs" || type == "MsgTeamScore") {
        const int team = parseInt(a(1));
        if (team >= 1 && team <= 2) { scores[team - 1] = parseInt(a(2)); haveScores = true; }
        return;
    }
    if (type == "MsgCTFAddTeam") {
        const int team = parseInt(a(1));
        if (team >= 1 && team <= 2) {
            names[team - 1] = a(2);
            scores[team - 1] = parseInt(a(4));
            haveScores = true;
        }
        return;
    }
    if (type == "MsgMissionStart") {
        reset();
        Event e;
        e.event = "new-match";
        e.text = "New match";
        events.push_back(e);
        return;
    }
}

// ---- Map files ---------------------------------------------------------

std::string classifyMissionObject(const std::string& className, const std::string& dataBlock) {
    if (className == "Turret") return "turret";
    if (className == "SpawnSphere") return "spawn";
    if (className == "ForceFieldBare") return "forcefield";
    if (className == "WayPoint") return "waypoint";
    if (className == "Item" && dataBlock == "Flag") return "flag";
    if (className == "StaticShape") {
        static const char* const keys[][2] = {
            {"StationInventory", "station"}, {"StationVehiclePad", "vehiclepad"},
            {"StationVehicle", "vehiclestation"}, {"Generator", "generator"}, {"Sensor", "sensor"},
            {"FlagStand", "flagstand"}, {"Banner", "banner"}, {"SolarPanel", "solar"},
            {"Teleporter", "teleporter"}};
        for (const auto& k : keys)
            if (dataBlock.find(k[0]) != std::string::npos) return k[1];
    }
    return "";
}

std::string buildInfoJson(int size, double square, double originX, double originY,
                          double heightScale, const Area& area) {
    Json j;
    j.beginObject();
    j.key("size").integer(size);
    j.key("square").num(square);
    j.key("origin").beginArray().num(originX).num(originY).endArray();
    j.key("height_scale").num(heightScale);
    if (area.valid) j.key("area").beginArray().num(area.x).num(area.y).num(area.w).num(area.h).endArray();
    if (area.valid && area.ceiling > 0)
        j.key("ceiling").beginArray().num(area.ceiling).num(area.range).endArray();
    j.endObject();
    return j.text();
}

std::string buildObjectsJson(const Area& area, const std::vector<MapObject>& objects) {
    Json j;
    j.beginObject();
    if (area.valid) j.key("area").beginArray().num(area.x).num(area.y).num(area.w).num(area.h).endArray();
    else j.key("area").null();
    if (area.valid && area.ceiling > 0)
        j.key("ceiling").beginArray().num(area.ceiling).num(area.range).endArray();
    else j.key("ceiling").null();
    j.key("objects").beginArray();
    for (const MapObject& o : objects) {
        j.beginObject();
        j.key("kind").str(o.kind);
        j.key("name").str(o.name);
        j.key("data").str(o.data);
        j.key("team").integer(o.team);
        j.key("pos").vec3(o.pos[0], o.pos[1], o.pos[2]);
        j.endObject();
    }
    j.endArray();
    j.endObject();
    return j.text();
}

std::string packTerrain(const std::vector<float>& heights, double heightScale) {
    std::string out;
    out.resize(heights.size() * 2);
    const double scale = heightScale > 0 ? heightScale : 1.0;
    for (size_t i = 0; i < heights.size(); ++i) {
        double v = std::floor(heights[i] / scale + 0.5);
        v = std::min(65535.0, std::max(0.0, v));
        const uint16_t u = (uint16_t)v;
        out[i * 2] = (char)(u & 0xff);
        out[i * 2 + 1] = (char)(u >> 8);
    }
    return out;
}

} // namespace Vision
