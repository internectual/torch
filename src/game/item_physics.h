#pragma once
// Item::processTick on the client (Item::updateVelocity and updatePos), in
// Torch's Y-up space. The engine casts from the top centre to the bottom
// centre for contact, then sweeps the box (up to three times) against the
// world. Box sweeps use a set of rays through the box's faces and corners.
#include "game/projectile_physics.h"
#include <array>
#include <cmath>

namespace ItemPhysics {

constexpr float TickSeconds = 0.032f;
constexpr float Gravity = -20.0f;          // Item::mGravity
constexpr float AtRestVelocity = 0.15f;    // sAtRestVelocity
constexpr float Backoff = 0.01f;           // off the contact surface

struct Params {
    float gravityMod = 1.0f;
    float maxVelocity = -1.0f;  // <= 0: unlimited
    float friction = 0.0f;
    float elasticity = 0.0f;
    float mass = 1.0f;
    float buoyancy = 0.0f;
    float drag = 0.0f;
    Point3F appliedForce{};
    bool sticky = false;
    // The object box's top and bottom centres relative to the item origin.
    Point3F topCentre{}, bottomCentre{};
    // Axis-aligned half extents in the current simulation space.
    Point3F halfExtents{};
};

inline float length(const Point3F& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

template <class Hit, class CastRay>
inline bool castBoxSweep(const Point3F& startOrigin, const Point3F& endOrigin,
                         const Point3F& centerOffset, const Point3F& halfExtents,
                         const CastRay& cast, Hit& bestHit, Point3F& bestOffset,
                         float& bestFraction) {
    const float x = std::fabs(halfExtents.x), y = std::fabs(halfExtents.y), z = std::fabs(halfExtents.z);
    const std::array<Point3F, 15> samples{{
        {0,0,0}, {x,0,0}, {-x,0,0}, {0,y,0}, {0,-y,0}, {0,0,z}, {0,0,-z},
        {x,y,z}, {x,y,-z}, {x,-y,z}, {x,-y,-z},
        {-x,y,z}, {-x,y,-z}, {-x,-y,z}, {-x,-y,-z}
    }};
    const Point3F movement{endOrigin.x - startOrigin.x, endOrigin.y - startOrigin.y,
                           endOrigin.z - startOrigin.z};
    const float lengthSquared = movement.x * movement.x + movement.y * movement.y + movement.z * movement.z;
    if (lengthSquared <= 1e-12f) return false;

    bool found = false;
    bestFraction = 1.0f;
    std::array<Point3F, 15> tried{};
    size_t triedCount = 0;
    for (const Point3F& sample : samples) {
        bool duplicate = false;
        for (size_t i = 0; i < triedCount; ++i)
            if (sample.x == tried[i].x && sample.y == tried[i].y && sample.z == tried[i].z) {
                duplicate = true;
                break;
            }
        if (duplicate) continue;
        tried[triedCount++] = sample;

        const Point3F offset{centerOffset.x + sample.x, centerOffset.y + sample.y,
                             centerOffset.z + sample.z};
        const Point3F a{startOrigin.x + offset.x, startOrigin.y + offset.y, startOrigin.z + offset.z};
        const Point3F b{endOrigin.x + offset.x, endOrigin.y + offset.y, endOrigin.z + offset.z};
        Hit hit{};
        if (!cast(a, b, hit)) continue;
        const float dx = hit.point.x - a.x, dy = hit.point.y - a.y, dz = hit.point.z - a.z;
        const float fraction = (dx * movement.x + dy * movement.y + dz * movement.z) / lengthSquared;
        if (!std::isfinite(fraction) || fraction < 0.0f || fraction > bestFraction) continue;
        found = true;
        bestFraction = fraction;
        bestHit = hit;
        bestOffset = sample;
    }
    return found;
}

// Subtract the velocity into the surface and friction; bounce by elasticity.
inline void respond(Point3F& vel, const Point3F& normal, float bd, const Params& params) {
    Point3F fv{vel.x + normal.x * bd, vel.y + normal.y * bd, vel.z + normal.z * bd};
    const float fvl = length(fv);
    if (fvl > 0.0f) {
        const float ff = bd * params.friction;
        if (ff < fvl) {
            const float scale = ff / fvl;
            fv = {fv.x * scale, fv.y * scale, fv.z * scale};
        }
    }
    const float push = bd * (1.0f + params.elasticity) + 0.002f;
    vel = {vel.x + normal.x * push - fv.x, vel.y + normal.y * push - fv.y,
           vel.z + normal.z * push - fv.z};
}

inline void updateVelocity(Point3F& vel, const Params& params, float gravity, float dt) {
    const float mass = std::isfinite(params.mass) && params.mass > 0.0f ? params.mass : 1.0f;
    const float gravityMod = std::isfinite(params.gravityMod) ? params.gravityMod : 1.0f;
    const float forceX = std::isfinite(params.appliedForce.x) ? params.appliedForce.x / mass : 0.0f;
    const float forceY = std::isfinite(params.appliedForce.y) ? params.appliedForce.y / mass : 0.0f;
    const float forceZ = std::isfinite(params.appliedForce.z) ? params.appliedForce.z / mass : 0.0f;
    vel.x += forceX * dt;
    vel.y += (gravity * gravityMod + forceY) * dt;
    vel.z += forceZ * dt;
    if (params.maxVelocity > 0.0f) {
        const float speed = length(vel);
        if (speed > params.maxVelocity * 1.05f) {
            const float k = (1.0f - params.maxVelocity / speed) * 0.1f;
            vel = {vel.x - vel.x * k, vel.y - vel.y * k, vel.z - vel.z * k};
        }
    }
    const float buoyancy = std::isfinite(params.buoyancy) ? params.buoyancy : 0.0f;
    vel.y -= buoyancy * gravity * gravityMod * dt;
    const float drag = std::isfinite(params.drag) ? params.drag : 0.0f;
    vel = {vel.x - vel.x * drag * dt, vel.y - vel.y * drag * dt, vel.z - vel.z * drag * dt};
}

// One tick. Returns true when the item comes to rest.
inline bool step(Point3F& pos, Point3F& vel, const Params& params,
                 const ProjectilePhysics::CastRay& cast) {
    updateVelocity(vel, params, Gravity, TickSeconds);

    bool contact = false;
    float time = TickSeconds;
    {
        const Point3F end{pos.x + vel.x * time, pos.y + vel.y * time, pos.z + vel.z * time};
        const Point3F a{pos.x + params.topCentre.x, pos.y + params.topCentre.y, pos.z + params.topCentre.z};
        const Point3F b{end.x + params.bottomCentre.x, end.y + params.bottomCentre.y,
                        end.z + params.bottomCentre.z};
        ProjectilePhysics::RayHit hit;
        if (cast(a, b, hit)) {
            const float bd = -(vel.x * hit.normal.x + vel.y * hit.normal.y + vel.z * hit.normal.z);
            if (bd >= 0.0f) {
                if (params.sticky) {
                    vel = {0, 0, 0};
                    return true;
                }
                respond(vel, hit.normal, bd, params);
                contact = true;
            }
        }
    }

    int count = 0;
    for (; count < 3; ++count) {
        const Point3F end{pos.x + vel.x * time, pos.y + vel.y * time, pos.z + vel.z * time};
        const Point3F centerOffset{(params.topCentre.x + params.bottomCentre.x) * 0.5f,
                                   (params.topCentre.y + params.bottomCentre.y) * 0.5f,
                                   (params.topCentre.z + params.bottomCentre.z) * 0.5f};
        Point3F halfExtents = params.halfExtents;
        halfExtents.y = std::max(halfExtents.y,
            std::fabs(params.topCentre.y - params.bottomCentre.y) * 0.5f);
        ProjectilePhysics::RayHit hit;
        Point3F sampleOffset{};
        float fraction = 1.0f;
        if (!castBoxSweep(pos, end, centerOffset, halfExtents, cast, hit, sampleOffset, fraction)) {
            pos = end;
            break;
        }
        pos = {hit.point.x - centerOffset.x - sampleOffset.x + hit.normal.x * Backoff,
               hit.point.y - centerOffset.y - sampleOffset.y + hit.normal.y * Backoff,
               hit.point.z - centerOffset.z - sampleOffset.z + hit.normal.z * Backoff};
        time -= time * fraction;
        const float bd = -(vel.x * hit.normal.x + vel.y * hit.normal.y + vel.z * hit.normal.z);
        if (bd > 0.0f) {
            if (params.sticky) {
                vel = {0, 0, 0};
                return true;
            }
            respond(vel, hit.normal, bd, params);
            contact = true;
        }
    }
    if (count == 3) vel = {0, 0, 0}; // couldn't move

    if (contact && length(vel) < AtRestVelocity) {
        vel = {0, 0, 0};
        return true;
    }
    return false;
}

} // namespace ItemPhysics
