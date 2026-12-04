// Vision feed: the Vision v1 JSON shapes the page's store.js consumes, the
// server-command parsing (kills, flags, scores, chat) and the map-file builders.
// No engine, no network.
#include "vision/vision_feed.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
#define HAS(text, needle) do { if ((text).find(needle) == std::string::npos) { \
    fprintf(stderr, "FAIL %s:%d: missing %s in %s\n", __FILE__, __LINE__, needle, (text).c_str()); ++failures; } } while (0)
#define LACKS(text, needle) do { if ((text).find(needle) != std::string::npos) { \
    fprintf(stderr, "FAIL %s:%d: unexpected %s in %s\n", __FILE__, __LINE__, needle, (text).c_str()); ++failures; } } while (0)

using namespace Vision;

static Frame sample() {
    Frame f;
    f.id = "torch";
    f.name = "treachery.rec";
    f.map = "Katabatic";
    f.gametype = "CTFGame";
    f.boot = "100-1";
    Player a;
    a.name = "Alpha \"Q\"";
    a.team = 1;
    a.hasPos = true; a.pos[0] = 10; a.pos[1] = -20; a.pos[2] = 30;
    a.hasYaw = true; a.yaw = 1.5;
    a.speed = 12; a.health = 80; a.energy = 55;
    a.hasStats = true; a.kills = 3; a.deaths = 1;
    Player b;
    b.name = "Bravo";
    b.team = 2;
    b.dead = true;
    b.outOfScope = true;
    f.players = {a, b};
    Flag fl;
    fl.team = 2; fl.status = "carried"; fl.carrier = "Alpha \"Q\""; fl.hasPos = true;
    fl.pos[0] = 10; fl.pos[1] = -20; fl.pos[2] = 31;
    f.flags.push_back(fl);
    WorldObject o;
    o.id = 12; o.kind = "turret"; o.team = 1; o.pos[0] = 1; o.pos[1] = 2; o.pos[2] = 3;
    f.objects.push_back(o);
    f.hasTeamScores = true; f.teamScores[0] = 4; f.teamScores[1] = 2;
    f.teamNames[0] = "Starwolf"; f.teamNames[1] = "Blood Eagle";
    f.limit = 8;
    f.area.valid = true; f.area.x = -512; f.area.y = -256; f.area.w = 1024; f.area.h = 800;
    return f;
}

static void shapes() {
    Frame f = sample();
    const std::string hello = helloJson(f, 1700000000.5);
    HAS(hello, "\"v\":1");
    HAS(hello, "\"src\":\"server\"");
    HAS(hello, "\"id\":\"torch\"");
    HAS(hello, "\"kind\":\"hello\"");
    HAS(hello, "\"role\":\"server\"");
    HAS(hello, "\"map\":\"Katabatic\"");
    HAS(hello, "\"gametype\":\"CTFGame\"");
    HAS(hello, "\"boot\":\"100-1\"");
    HAS(hello, "\"t\":1700000000.500");  // epoch seconds, not rounded to six digits

    const std::string state = stateJson(f, 1700000000.5);
    HAS(state, "\"kind\":\"state\"");
    HAS(state, "\"viewers\":[{\"name\":\"Alpha \\\"Q\\\"\"");  // escaping
    HAS(state, "\"pos\":[10,-20,30]");
    HAS(state, "\"yaw\":1.5");
    HAS(state, "\"kills\":3");
    HAS(state, "\"deaths\":1");
    HAS(state, "\"dead\":true");
    HAS(state, "\"flags\":[{\"team\":2,\"status\":\"carried\",\"carrier\":\"Alpha \\\"Q\\\"\",\"pos\":[10,-20,31]}]");
    HAS(state, "\"objects\":[{\"id\":12,\"kind\":\"turret\",\"team\":1,\"pos\":[1,2,3],\"destroyed\":false}]");
    HAS(state, "\"team_scores\":[4,2]");
    HAS(state, "\"match\":{\"limit\":8,\"over\":false}");
    HAS(state, "\"area\":{\"x\":-512,\"y\":-256,\"w\":1024,\"h\":800,");
    LACKS(state, "\"replay\"");
    // Bravo has no position, yaw or stats: the page must not see invented ones.
    const size_t bravo = state.find("\"name\":\"Bravo\"");
    CHECK(bravo != std::string::npos);
    const std::string tail = state.substr(bravo, state.find('}', bravo) - bravo);
    LACKS(tail, "\"pos\"");
    LACKS(tail, "\"yaw\"");
    LACKS(tail, "\"kills\"");
    HAS(tail, "\"out_of_scope\":true");

    // Without scores the page falls back to kill totals: no team_scores key at all.
    f.hasTeamScores = false;
    LACKS(stateJson(f, 1), "team_scores");

    f.replay = true; f.recording = "treachery.rec"; f.replayTime = 12; f.replayTotal = 600;
    const std::string replay = stateJson(f, 1);
    HAS(replay, "\"replay\":{\"recording\":\"treachery.rec\",\"cycle\":0,\"status\":\"playing\"");
}

static void eventsAndChat() {
    Frame f = sample();
    Event kill;
    kill.event = "kill"; kill.who = "Alpha"; kill.killer = "Alpha"; kill.victim = "Bravo";
    kill.weapon = "Blaster"; kill.damageType = "7"; kill.text = "Alpha killed Bravo";
    const double pos[3] = {1, 2, 3};
    const std::string e = eventJson(f, kill, pos, 5);
    HAS(e, "\"kind\":\"event\"");
    HAS(e, "\"event\":\"kill\"");
    HAS(e, "\"killer\":\"Alpha\"");
    HAS(e, "\"victim\":\"Bravo\"");
    HAS(e, "\"weapon\":\"Blaster\"");
    HAS(e, "\"damage_type\":\"7\"");
    HAS(e, "\"pos\":[1,2,3]");
    Event take;
    take.event = "take"; take.who = "Alpha"; take.text = "Alpha took the Blood Eagle flag.";
    const std::string t = eventJson(f, take, nullptr, 5);
    LACKS(t, "\"killer\"");
    LACKS(t, "\"pos\"");
    Chat c;
    c.from = "Alpha"; c.text = "Alpha: hi\nthere"; c.channel = "team"; c.team = 1;
    const std::string cj = chatJson(f, c, 5);
    HAS(cj, "\"kind\":\"chat\"");
    HAS(cj, "\"channel\":\"team\"");
    HAS(cj, "hi\\nthere");
}

static std::vector<std::string> msg(const char* type, const char* tmpl, std::vector<std::string> a) {
    std::vector<std::string> raw = {"ServerMessage", type, tmpl};
    raw.insert(raw.end(), a.begin(), a.end());
    return raw;
}

static void parsing() {
    Messages m;
    std::vector<Event> ev;
    std::vector<Chat> chat;
    // defaultGame.cs: %1 victim, %4 killer, %7 damage type (build 25034 sends no %8).
    // Strings arrive as the engine expands tagged ones: "<tag id> <text>".
    m.command({"ServerMessage", "\001406 MsgHeadshotKill", "\001405 Alpha drills right through Bravo's braincase.",
               "\001380 Bravo", "\001351 him", "\001350 his", "\001404 Alpha", "\001351 him", "\001350 his", "6"}, ev, chat);
    CHECK(ev.size() == 1);
    CHECK(ev[0].event == "kill" && ev[0].killer == "Alpha" && ev[0].victim == "Bravo");
    CHECK(ev[0].weapon.empty() && ev[0].damageType == "6");
    CHECK(ev[0].text == "Alpha drills right through Bravo's braincase.");
    int k = -1, d = -1;
    CHECK(m.kills("Alpha", k, d) && k == 1 && d == 0);
    CHECK(m.kills("Bravo", k, d) && k == 0 && d == 1);
    // A world kill has an empty killer: a death for the victim only.
    ev.clear();
    m.command({"ServerMessage", "\001385 msgVehicleKill", "\001384 Bravo is struck down by an empty vehicle.",
               "\001314 Bravo", "\001351 him", "\001350 his", "", "\001348 her", "\001348 her", "13"}, ev, chat);
    CHECK(ev.size() == 1 && ev[0].killer.empty() && ev[0].who == "Bravo");
    CHECK(m.kills("Bravo", k, d) && k == 0 && d == 2);
    // Eight arguments (a damage type text) still parse.
    ev.clear();
    m.command(msg("msgLegitKill", "\x02%4 killed %1 with a %8.",
                  {"Bravo", "him", "his", "Alpha", "him", "his", "7", "blaster"}), ev, chat);
    CHECK(ev.size() == 1 && ev[0].weapon == "blaster" && ev[0].text == "Alpha killed Bravo with a blaster.");
    CHECK(m.kills("Alpha", k, d) && k == 2);
    // Messages that merely start with "msg" are not kills.
    ev.clear();
    m.command({"ServerMessage", "\001392 msgInvDes", "\001391 You received a 2 point bonus.", "2"}, ev, chat);
    m.command({"ServerMessage", "\00179 MsgSystemClock", "", "30", "1.7e+06"}, ev, chat);
    CHECK(ev.empty());

    // Flags: %1 name, %2 team name, %3 flag team.
    ev.clear();
    m.command(msg("MsgCTFFlagTaken", "\x04%1 took the %2 flag.~wfx/misc/flag_snatch.wav",
                  {"Alpha", "Blood Eagle", "2", "Alpha"}), ev, chat);
    CHECK(ev.size() == 1 && ev[0].event == "take" && ev[0].who == "Alpha" && ev[0].team == 2);
    CHECK(ev[0].text == "Alpha took the Blood Eagle flag.");  // the ~w sound tag is dropped
    CHECK(m.flagNote(2).status == "carried" && m.flagNote(2).carrier == "Alpha");
    ev.clear();
    m.command(msg("MsgCTFFlagDropped", "%1 dropped the %2 flag.", {"Alpha", "Blood Eagle", "2"}), ev, chat);
    CHECK(ev[0].event == "drop" && m.flagNote(2).status == "dropped");
    ev.clear();
    m.command(msg("MsgCTFFlagCapped", "%1 captured the %2 flag!", {"Alpha", "Blood Eagle", "2", "1"}), ev, chat);
    CHECK(ev[0].event == "capture" && m.flagNote(2).status == "home");
    ev.clear();
    // "0" stands for nobody ("The flag was returned to base").
    m.command(msg("MsgCTFFlagReturned", "The %2 flag was returned.", {"0", "Blood Eagle", "2"}), ev, chat);
    CHECK(ev[0].event == "return" && ev[0].who.empty());

    // Scores.
    CHECK(!m.hasTeamScores());
    ev.clear();
    m.command(msg("MsgCTFAddTeam", "", {"1", "Starwolf", "<Flag:Home>", "3"}), ev, chat);
    m.command(msg("MsgCTFAddTeam", "", {"2", "Blood Eagle", "<Flag:Home>", "1"}), ev, chat);
    CHECK(m.hasTeamScores() && m.teamScore(1) == 3 && m.teamScore(2) == 1);
    CHECK(m.teamName(1) == "Starwolf" && m.teamName(2) == "Blood Eagle");
    m.command(msg("MsgTeamScoreIs", "", {"2", "5"}), ev, chat);
    CHECK(m.teamScore(2) == 5);
    CHECK(ev.empty());  // score messages are not events

    // Chat: [ChatMessage, sender, voice, pitch, template, a1...].
    m.command({"ChatMessage", "1234", "", "1.0", "\x06%1: \x04%2", "Alpha", "gg"}, ev, chat);
    CHECK(chat.size() == 1 && chat[0].from == "Alpha" && chat[0].text == "Alpha: gg");
    // As a recording delivers it: the template already filled, names tagged and with markup.
    chat.clear();
    m.command({"ChatMessage", "1769", "\001312 Male1", "1", "\001" "311 \x10\x0b]|sh|[ \x08" "Cruger\x11: ffs",
               "\001" "310 \x10\x0b]|sh|[ \x08" "Cruger\x11", "ffs"}, ev, chat);
    CHECK(chat.size() == 1 && chat[0].from == "]|sh|[ Cruger" && chat[0].text == "]|sh|[ Cruger: ffs");
    CHECK(plainName("\x10\x0b]|sh|[ \x08S A R i N\x11") == "]|sh|[ S A R i N");
    // An empty message is nothing.
    chat.clear();
    m.command({"ChatMessage", "1234", "", "1.0", "", "Alpha", ""}, ev, chat);
    CHECK(chat.empty());

    // Match end and restart.
    ev.clear();
    m.command({"MissionEnd"}, ev, chat);
    CHECK(ev.size() == 1 && ev[0].event == "match-over" && m.matchOver());
    ev.clear();
    m.command(msg("MsgMissionStart", "", {}), ev, chat);
    CHECK(ev.size() == 1 && ev[0].event == "new-match" && !m.matchOver() && !m.hasTeamScores());
    CHECK(!m.kills("Alpha", k, d));

    // Garbage in, nothing out.
    ev.clear();
    m.command({}, ev, chat);
    m.command({"ServerMessage"}, ev, chat);
    m.command({"SomethingElse", "x", "y"}, ev, chat);
    CHECK(ev.empty());
}

static void mapFiles() {
    CHECK(mapKey("Katabatic") == "katabatic");
    CHECK(classifyMissionObject("Turret", "") == "turret");
    CHECK(classifyMissionObject("Item", "Flag") == "flag");
    CHECK(classifyMissionObject("Item", "RepairKit").empty());
    CHECK(classifyMissionObject("StaticShape", "StationInventory") == "station");
    CHECK(classifyMissionObject("StaticShape", "GeneratorLarge") == "generator");
    CHECK(classifyMissionObject("StaticShape", "SolarPanel") == "solar");
    CHECK(classifyMissionObject("StaticShape", "Nothing").empty());
    CHECK(classifyMissionObject("InteriorInstance", "").empty());

    Area area;
    area.valid = true; area.x = -512; area.y = -256; area.w = 1024; area.h = 800;
    const std::string info = buildInfoJson(256, 8, -1024, -1024, 0.03125, area);
    HAS(info, "\"size\":256");
    HAS(info, "\"square\":8");
    HAS(info, "\"origin\":[-1024,-1024]");
    HAS(info, "\"height_scale\":0.03125");
    HAS(info, "\"area\":[-512,-256,1024,800]");
    LACKS(info, "\"ceiling\"");

    MapObject o;
    o.kind = "flagstand"; o.name = "Team1Flag"; o.data = "FlagStand"; o.team = 1;
    o.pos[0] = 1.5; o.pos[1] = 2.5; o.pos[2] = 3.5;
    const std::string objs = buildObjectsJson(area, {o});
    HAS(objs, "\"objects\":[{\"kind\":\"flagstand\",\"name\":\"Team1Flag\",\"data\":\"FlagStand\",\"team\":1,\"pos\":[1.5,2.5,3.5]}]");
    HAS(objs, "\"ceiling\":null");
    HAS(buildObjectsJson(Area{}, {}), "\"area\":null");

    // terrain.bin: little-endian uint16, raw = height / scale, clamped.
    const std::string bin = packTerrain({0.0f, 1.0f, 100.0f, -5.0f, 3000.0f}, 0.03125);
    CHECK(bin.size() == 10);
    auto u16 = [&](size_t i) { return (unsigned)((unsigned char)bin[i * 2] | ((unsigned char)bin[i * 2 + 1] << 8)); };
    CHECK(u16(0) == 0);
    CHECK(u16(1) == 32);
    CHECK(u16(2) == 3200);
    CHECK(u16(3) == 0);      // below zero clamps
    CHECK(u16(4) == 65535);  // above the range clamps
}

int main() {
    shapes();
    eventsAndChat();
    parsing();
    mapFiles();
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("vision feed: all checks passed\n");
    return 0;
}
