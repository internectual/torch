#pragma once
// Camera tours of mission objectives (flags, generators, stations, turrets) and
// numbered quick cams, in the spirit of MapGenius' tours and saved cameras.
//
// Pure logic. Positions are Torque space (x east, y north, z up). The caller
// supplies the subjects, a line-of-sight probe, and applies the returned pose
// to whatever camera it drives (free cam, demo orbit). Nothing here touches the
// network, the simulation or datablocks, so it is invisible to retail peers.
#include "core/math.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace CameraTour {

enum class Kind { Flag = 0, Generator, Station, Turret, Other };

inline unsigned kindBit(Kind k) { return 1u << (unsigned)k; }
constexpr unsigned AllKinds = 0x1fu;

struct Subject {
    Kind kind = Kind::Other;
    Point3F pos{};
    float radius = 3.0f;   // rough size, metres
    std::string name;
    int id = -1;            // demo ghost slot, or -1 for a mission object
    uint64_t lifetime = 0;  // tells apart two ghosts that reuse a slot
};

struct Pose {
    Point3F position{};
    Point3F target{};
};

inline std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Classify by class name and shape/datablock name, e.g. ("StaticShape",
// "flag.dts"), ("StaticShape", "generator_large"), ("Turret", "").
inline Kind classify(const std::string& className, const std::string& shapeOrDatablock) {
    const std::string c = lower(className), s = lower(shapeOrDatablock);
    auto has = [&](const char* word) {
        return c.find(word) != std::string::npos || s.find(word) != std::string::npos;
    };
    // Buildings are not objectives, whatever their file is called (flagbridge.dif).
    if (c == "interiorinstance" || s.find(".dif") != std::string::npos) return Kind::Other;
    if (c == "turret" || has("turret")) return Kind::Turret;
    // A flag stand sits under its flag, so counting it would visit each flag twice.
    if (has("flagstand")) return Kind::Other;
    if (has("flag")) return Kind::Flag;
    if (has("generator")) return Kind::Generator;
    if (has("station")) return Kind::Station;
    return Kind::Other;
}

// Parse a comma/space separated word list such as "flags stations" into a mask.
// Unknown words are ignored; an empty or all-unknown list means every kind.
inline unsigned parseKinds(const std::string& text) {
    unsigned mask = 0;
    std::string word;
    auto flush = [&] {
        const std::string w = lower(word);
        word.clear();
        if (w.empty()) return;
        if (w == "flag" || w == "flags") mask |= kindBit(Kind::Flag);
        else if (w == "generator" || w == "generators" || w == "gen" || w == "gens") mask |= kindBit(Kind::Generator);
        else if (w == "station" || w == "stations") mask |= kindBit(Kind::Station);
        else if (w == "turret" || w == "turrets") mask |= kindBit(Kind::Turret);
        else if (w == "all") mask = AllKinds;
    };
    for (char ch : text) {
        if (ch == ',' || ch == ' ' || ch == ';' || ch == '\t') flush();
        else word.push_back(ch);
    }
    flush();
    return mask ? mask : AllKinds;
}

inline float distSq(const Point3F& a, const Point3F& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

// Order stops by kind (flags, generators, stations, turrets), and within a kind
// by nearest neighbour, so the camera does not zig-zag across the map. The start
// of each kind is the stop nearest the end of the previous kind. Deterministic.
inline std::vector<Subject> buildTour(std::vector<Subject> subjects, unsigned mask = AllKinds) {
    std::vector<Subject> out;
    Point3F cursor{};
    bool haveCursor = false;
    for (int k = 0; k < 4; ++k) {
        std::vector<Subject> group;
        for (const Subject& s : subjects)
            if ((int)s.kind == k && (mask & kindBit(s.kind))) group.push_back(s);
        std::stable_sort(group.begin(), group.end(), [](const Subject& a, const Subject& b) {
            if (a.pos.x != b.pos.x) return a.pos.x < b.pos.x;
            return a.pos.y < b.pos.y;
        });
        while (!group.empty()) {
            size_t pick = 0;
            if (haveCursor) {
                float best = distSq(group[0].pos, cursor);
                for (size_t i = 1; i < group.size(); ++i) {
                    const float d = distSq(group[i].pos, cursor);
                    if (d < best) { best = d; pick = i; }
                }
            }
            cursor = group[pick].pos;
            haveCursor = true;
            out.push_back(group[pick]);
            group.erase(group.begin() + (std::ptrdiff_t)pick);
        }
    }
    return out;
}

// How much of the segment from -> to (Torque space) is clear of the static
// world: the fraction up to the first hit, or 1 when nothing is in the way.
using SightProbe = std::function<float(const Point3F& from, const Point3F& to)>;

// The point on from -> to that stays `margin` metres short of anything the
// probe reports, so objectives indoors are viewed from inside their room.
inline Point3F clearPoint(const Point3F& from, const Point3F& to, const SightProbe& sight,
                          float margin = 0.4f) {
    if (!sight) return to;
    const float fraction = sight(from, to);
    const float length = std::sqrt(distSq(from, to));
    if (!std::isfinite(fraction) || fraction >= 1.0f || length <= 0.0f) return to;
    const float clear = std::max(0.0f, fraction) * length;
    // In very tight spots keep half the clear distance rather than none.
    const float keep = std::max(clear - margin, clear * 0.5f) / length;
    return {from.x + (to.x - from.x) * keep, from.y + (to.y - from.y) * keep,
            from.z + (to.z - from.z) * keep};
}

// The part of the circle a stop is viewed from.
struct Arc {
    float start = 0.8f;  // radians
    float rate = 0.35f;  // radians per second
};

inline float orbitRadius(const Subject& s) { return std::clamp(s.radius * 3.0f, 8.0f, 60.0f); }

// Slow orbit around a subject. t is seconds since the stop began. The camera is
// pulled toward the subject when a wall, ceiling or hill is in the way.
inline Pose orbitPose(const Subject& s, float t, const SightProbe& sight = nullptr, Arc arc = {}) {
    const float radius = orbitRadius(s);
    const float angle = arc.rate * t + arc.start;
    const float height = std::clamp(s.radius * 1.2f, 4.0f, 25.0f);
    Pose p;
    // Probe from just above the subject's origin, which usually sits on a floor.
    const Point3F anchor{s.pos.x, s.pos.y, s.pos.z + 0.5f};
    p.target = clearPoint(anchor, {s.pos.x, s.pos.y, s.pos.z + std::clamp(s.radius * 0.5f, 0.5f, 3.0f)},
                          sight);
    p.position = clearPoint(p.target,
                            {s.pos.x + std::cos(angle) * radius, s.pos.y + std::sin(angle) * radius,
                             s.pos.z + height},
                            sight);
    return p;
}

// Pick, once per stop, an arc that keeps the camera far enough from the subject
// for the whole dwell. A wall behind the subject would otherwise pull the camera
// on top of it. Prefers the default arc, then shorter sweeps in tight rooms; if
// nothing has enough room, takes the arc whose closest point is farthest away.
inline Arc chooseArc(const Subject& s, float dwell, const SightProbe& sight) {
    const Arc preferred;
    if (!sight || !(dwell > 0.0f)) return preferred;
    const float need = std::min(std::clamp(s.radius * 1.8f, 5.0f, 25.0f), orbitRadius(s));
    constexpr int Starts = 24, Samples = 9;
    constexpr float Turn = 6.28318530718f;
    Arc best = preferred;
    float bestRoom = -1.0f;
    for (const float scale : {1.0f, 0.5f, 0.2f}) {
        for (int i = 0; i < Starts; ++i) {
            const Arc arc{preferred.start + Turn * (float)i / Starts, preferred.rate * scale};
            float room = std::numeric_limits<float>::max();
            for (int k = 0; k < Samples && room > bestRoom; ++k) {
                const Pose p = orbitPose(s, dwell * (float)k / (Samples - 1), sight, arc);
                room = std::min(room, std::sqrt(distSq(p.position, p.target)));
            }
            if (room >= need) return arc;
            if (room > bestRoom) { bestRoom = room; best = arc; }
        }
    }
    return best;
}

class Tour {
public:
    // dwell: seconds on each stop. Loops forever until stopped.
    void start(std::vector<Subject> stops, float now, float dwell = 8.0f) {
        stops_ = std::move(stops);
        dwell_ = std::max(1.0f, dwell);
        startTime_ = now;
        active_ = !stops_.empty();
        arcStop_ = NoStop;
    }
    void stop() { active_ = false; }
    bool active() const { return active_; }
    size_t size() const { return stops_.size(); }

    // Index of the stop shown at `now` (loops). Time going backwards restarts.
    size_t stopIndex(float now) const {
        if (stops_.empty()) return 0;
        const float t = std::max(0.0f, now - startTime_);
        return (size_t)(t / dwell_) % stops_.size();
    }

    std::optional<Pose> pose(float now, const SightProbe& sight = nullptr) {
        if (!active_ || stops_.empty()) return std::nullopt;
        if (now < startTime_) startTime_ = now;
        const float t = now - startTime_;
        const size_t i = stopIndex(now);
        const float within = t - std::floor(t / dwell_) * dwell_;
        if (i != arcStop_) {
            arc_ = chooseArc(stops_[i], dwell_, sight);
            arcStop_ = i;
        }
        return orbitPose(stops_[i], within, sight, arc_);
    }

    // The stop shown at `now`, for a caller whose subjects move.
    Subject* mutableCurrent(float now) {
        return active_ && !stops_.empty() ? &stops_[stopIndex(now)] : nullptr;
    }

    const Subject* current(float now) const {
        return active_ && !stops_.empty() ? &stops_[stopIndex(now)] : nullptr;
    }

private:
    static constexpr size_t NoStop = (size_t)-1;
    std::vector<Subject> stops_;
    Arc arc_{};
    size_t arcStop_ = NoStop;
    float dwell_ = 8.0f;
    float startTime_ = 0.0f;
    bool active_ = false;
};

// Ten numbered saved cameras (0-9), round-tripped through text so they can be
// shared in chat or a link: "x y z tx ty tz".
class QuickCams {
public:
    static constexpr int Slots = 10;

    bool save(int slot, const Pose& pose) {
        if (slot < 0 || slot >= Slots || !finite(pose)) return false;
        slots_[(size_t)slot] = pose;
        used_[(size_t)slot] = true;
        return true;
    }
    std::optional<Pose> get(int slot) const {
        if (slot < 0 || slot >= Slots || !used_[(size_t)slot]) return std::nullopt;
        return slots_[(size_t)slot];
    }
    void clear() { used_.fill(false); }

    static std::string format(const Pose& p) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%.2f %.2f %.2f %.2f %.2f %.2f", p.position.x, p.position.y,
                      p.position.z, p.target.x, p.target.y, p.target.z);
        return buf;
    }
    static std::optional<Pose> parse(const std::string& text) {
        std::string t = text;
        for (char& c : t) if (c == ',') c = ' ';
        float v[6];
        int consumed = 0;
        if (std::sscanf(t.c_str(), "%f %f %f %f %f %f%n", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                        &consumed) != 6)
            return std::nullopt;
        for (size_t i = (size_t)consumed; i < t.size(); ++i)
            if (!std::isspace((unsigned char)t[i])) return std::nullopt;  // trailing junk
        Pose p{{v[0], v[1], v[2]}, {v[3], v[4], v[5]}};
        if (!finite(p)) return std::nullopt;
        return p;
    }

private:
    static bool finite(const Pose& p) {
        return std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z) &&
               std::isfinite(p.target.x) && std::isfinite(p.target.y) && std::isfinite(p.target.z);
    }
    std::array<Pose, Slots> slots_{};
    std::array<bool, Slots> used_{};
};

} // namespace CameraTour
