#pragma once
// The Vision v1 telemetry messages torch publishes, as plain data and JSON.
// Nothing here knows the engine: the engine glue (vision_service) fills a
// Frame from the game's ghosts and roster once per tick, feeds server
// commands to Messages, and publishes the strings these functions return.
// The same Frame also drives the native canvas view, so the browser page and
// the in-window view always agree.
//
// Coordinates are Torque world space (x east, y north, z up). yaw is the page's
// convention: 0 faces +Y and positive turns toward +X.
#include <cstdint>
#include <string>
#include <vector>

namespace Vision {

struct Player {
    std::string name;
    int team = 0;                 // 1 Starwolf, 2 Blood Eagle, 0 none
    bool hasPos = false;
    double pos[3] = {0, 0, 0};
    bool hasYaw = false;
    double yaw = 0;
    double speed = 0;
    double health = 100;          // percent
    double energy = 100;          // percent
    bool dead = false;
    bool observer = false;        // a viewing camera, not a player
    bool hasScore = false;
    int score = 0;
    int kills = 0;
    int deaths = 0;
    bool hasStats = false;        // kills/deaths known
    int ping = -1;
    bool controlled = false;      // the player this client plays or follows
    bool outOfScope = false;      // on the roster but not ghosted to this client: no position
};

struct Flag {
    int team = 0;
    std::string status = "home";  // home | carried | dropped
    std::string carrier;
    bool hasPos = false;
    double pos[3] = {0, 0, 0};
};

// A ghosted world object the page draws (turret, station, generator, ...).
struct WorldObject {
    int id = 0;                   // ghost index
    std::string kind;             // flag turret beacon sensor mine station generator forcefield
    int team = 0;
    double pos[3] = {0, 0, 0};
    bool destroyed = false;
};

struct Area {
    bool valid = false;
    double x = 0, y = 0, w = 0, h = 0;
    double ceiling = 0, range = 0;
};

struct Frame {
    std::string id = "torch";         // server source id
    std::string name;                 // server name or recording
    std::string map;                  // mission name as the page requests /map/<map>/...
    std::string gametype;
    std::string address;              // host:port when joined
    std::string boot;                 // changes when the session/recording changes
    bool replay = false;
    std::string recording;
    double replayTime = 0, replayTotal = 0;
    std::vector<Player> players;
    std::vector<Flag> flags;
    std::vector<WorldObject> objects;
    bool hasTeamScores = false;
    int teamScores[2] = {0, 0};
    std::string teamNames[2];
    bool matchOver = false;
    int limit = 0;
    Area area;
    int pingMs = -1;
};

// One telemetry event / chat line, before JSON.
struct Event {
    std::string event;            // kill take capture drop return match-over new-match
    std::string who;
    std::string killer, victim, weapon, damageType;
    std::string text;
    int team = 0;
};
struct Chat {
    std::string channel = "global";   // global | team | server
    std::string from;
    std::string text;
    int team = 0;
};

std::string helloJson(const Frame& f, double t);
std::string stateJson(const Frame& f, double t);
// pos may be null.
std::string eventJson(const Frame& f, const Event& e, const double* pos, double t);
std::string chatJson(const Frame& f, const Chat& c, double t);

// Turns the server commands a client receives (ServerMessage, ChatMessage,
// MissionEnd) into events and chat, and keeps the tallies the game does not
// ghost: kills, deaths, team scores and flag status.
class Messages {
public:
    void reset();
    // raw is the command as received: [name, tag, template, a1, a2, ...].
    void command(const std::vector<std::string>& raw, std::vector<Event>& events,
                 std::vector<Chat>& chat);
    bool kills(const std::string& name, int& kills, int& deaths) const;
    bool hasTeamScores() const { return haveScores; }
    int teamScore(int team) const { return team >= 1 && team <= 2 ? scores[team - 1] : 0; }
    const std::string& teamName(int team) const { return names[team >= 1 && team <= 2 ? team - 1 : 0]; }
    bool matchOver() const { return over; }
    // Flag state the server announced, by flag team.
    struct FlagNote { std::string status = "home"; std::string carrier; };
    const FlagNote& flagNote(int team) const { return flagNotes[team >= 1 && team <= 2 ? team - 1 : 0]; }

private:
    struct Tally { int kills = 0, deaths = 0; };
    std::vector<std::pair<std::string, Tally>> tallies;
    int scores[2] = {0, 0};
    std::string names[2];
    bool haveScores = false;
    bool over = false;
    FlagNote flagNotes[2];
    Tally& tally(const std::string& name);
};

// Map files the page requests under /map/<name>/ (pure builders).
struct MapObject {
    std::string kind, name, data;
    int team = 0;
    double pos[3] = {0, 0, 0};
};
// shazbot_viz.py mission_objects: the kind the page draws for a mission object,
// or "" when it is not one of them. dataBlock may be empty.
std::string classifyMissionObject(const std::string& className, const std::string& dataBlock);
std::string buildInfoJson(int size, double square, double originX, double originY,
                          double heightScale, const Area& area);
std::string buildObjectsJson(const Area& area, const std::vector<MapObject>& objects);
// terrain.bin: little-endian uint16 heights, row-major, raw = height / heightScale.
std::string packTerrain(const std::vector<float>& heights, double heightScale);

// Tribes names carry colour and font markup in control characters (clan-tag
// brackets, font switches). Everything the page and the canvas show, and every
// name used to match players, goes through this.
std::string plainName(const std::string& s);

// "Katabatic" style display forms are lowercase in /map/<name>/ requests.
std::string mapKey(const std::string& mission);

} // namespace Vision
