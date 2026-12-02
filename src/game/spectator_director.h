#pragma once
// Auto-director for demo and observer viewing: picks which player to follow.
//
// Pure logic with no engine dependencies. The caller fills one Candidate per
// visible player each tick and follows the returned id. Deterministic: equal
// scores resolve to the lower id, and no random numbers are used, so the same
// recording always produces the same cut list.
#include "core/math.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace SpectatorDirector {

struct Candidate {
    int id = -1;                       // ghost id the caller can follow
    Point3F pos{};                     // Torque space
    float speed = 0.0f;                // m/s
    bool alive = true;
    bool flagCarrier = false;
    bool inVehicle = false;
    float secondsSinceDamage = 1e9f;   // damage dealt or taken
    float secondsSinceKill = 1e9f;     // a kill by or of this player
    float objectiveDistance = -1.0f;   // metres to the nearest flag/generator, <0 unknown
    int nearbyPlayers = 0;             // other players within about 60 m
};

struct Params {
    float minShotSeconds = 6.0f;       // never cut sooner than this unless preempted
    float maxShotSeconds = 20.0f;      // force a change of angle after this
    float switchMargin = 1.3f;         // a challenger must beat the current shot by this factor
    float preemptFactor = 2.5f;        // ...or this factor to cut in after half the minimum
    float repeatCooldown = 25.0f;      // a recently shown player is scored lower
    float repeatPenalty = 0.5f;
};

inline float recency(float seconds, float scale) {
    if (!(seconds >= 0.0f) || seconds > 15.0f) return 0.0f;
    return 1.0f / (1.0f + seconds / scale);
}

// Interest score. Zero for anyone who cannot be followed.
inline float score(const Candidate& c) {
    if (!c.alive || c.id < 0) return 0.0f;
    float s = 1.0f;
    if (c.flagCarrier) s += 6.0f;
    s += 4.0f * recency(c.secondsSinceDamage, 3.0f);
    s += 5.0f * recency(c.secondsSinceKill, 3.0f);
    if (c.objectiveDistance >= 0.0f)
        s += 3.0f * std::clamp(1.0f - c.objectiveDistance / 150.0f, 0.0f, 1.0f);
    s += 0.4f * (float)std::clamp(c.nearbyPlayers, 0, 6);
    s += 1.5f * std::clamp(c.speed / 60.0f, 0.0f, 1.0f);
    if (c.inVehicle) s += 1.0f;
    return s;
}

class Director {
public:
    void reset() {
        current_ = -1;
        shotStart_ = 0.0f;
        lastShown_.clear();
    }

    int current() const { return current_; }
    float shotStart() const { return shotStart_; }

    // Returns the id to follow now, or -1 when nobody can be followed.
    int update(const std::vector<Candidate>& candidates, float now, const Params& p = {}) {
        // A seek backwards in a recording invalidates shot timing.
        if (now < shotStart_) {
            shotStart_ = now;
            lastShown_.clear();
        }

        const Candidate* cur = nullptr;
        const Candidate* best = nullptr;
        float bestScore = 0.0f;
        float curScore = 0.0f;
        for (const Candidate& c : candidates) {
            const float s = adjusted(c, now, p);
            if (s <= 0.0f) continue;
            if (c.id == current_) { cur = &c; curScore = s; }
            if (!best || s > bestScore || (s == bestScore && c.id < best->id)) {
                best = &c;
                bestScore = s;
            }
        }
        if (!best) {
            current_ = -1;
            return -1;
        }
        if (!cur) return cut(best->id, now);

        const float elapsed = now - shotStart_;
        if (best->id != cur->id) {
            const bool preempt = elapsed >= p.minShotSeconds * 0.5f &&
                                 bestScore >= curScore * p.preemptFactor;
            const bool settled = elapsed >= p.minShotSeconds && bestScore >= curScore * p.switchMargin;
            if (preempt || settled) return cut(best->id, now);
        }
        if (elapsed >= p.maxShotSeconds) {
            // Change the angle: best other player, if still reasonably interesting.
            const Candidate* other = nullptr;
            float otherScore = 0.0f;
            for (const Candidate& c : candidates) {
                if (c.id == current_) continue;
                const float s = adjusted(c, now, p);
                if (s <= 0.0f) continue;
                if (!other || s > otherScore || (s == otherScore && c.id < other->id)) {
                    other = &c;
                    otherScore = s;
                }
            }
            if (other && otherScore >= curScore * 0.5f) return cut(other->id, now);
            shotStart_ = now;  // nothing better: stay, restart the clock
        }
        return current_;
    }

private:
    float adjusted(const Candidate& c, float now, const Params& p) const {
        float s = score(c);
        if (s <= 0.0f || c.id == current_) return s;
        auto it = lastShown_.find(c.id);
        if (it != lastShown_.end() && now - it->second < p.repeatCooldown) s *= p.repeatPenalty;
        return s;
    }

    int cut(int id, float now) {
        if (current_ >= 0) lastShown_[current_] = now;
        current_ = id;
        shotStart_ = now;
        return current_;
    }

    int current_ = -1;
    float shotStart_ = 0.0f;
    std::unordered_map<int, float> lastShown_;
};

} // namespace SpectatorDirector
