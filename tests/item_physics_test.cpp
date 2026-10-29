#include "game/item_physics.h"
#include <cassert>
#include <cmath>

static bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) < eps; }

// Flat ground at y = 0 for the cast.
static bool ground(const Point3F& a, const Point3F& b, ProjectilePhysics::RayHit& hit) {
    if (a.y >= 0.0f && b.y < 0.0f) {
        hit.t = a.y / (a.y - b.y);
        hit.point = {a.x + (b.x - a.x) * hit.t, 0.0f, a.z + (b.z - a.z) * hit.t};
        hit.normal = {0, 1, 0};
        return true;
    }
    return false;
}

static bool wallX(const Point3F& a, const Point3F& b, ProjectilePhysics::RayHit& hit) {
    const float dx = b.x - a.x;
    if (dx <= 0.0f || a.x > 1.0f || b.x < 1.0f) return false;
    hit.t = (1.0f - a.x) / dx;
    hit.point = {1.0f, a.y + (b.y - a.y) * hit.t, a.z + (b.z - a.z) * hit.t};
    hit.normal = {-1,0,0};
    return true;
}

int main() {
    ItemPhysics::Params params;
    params.friction = 0.6f;
    params.elasticity = 0.2f;
    // Free fall: gravity -20 x gravityMod per 32 ms tick.
    Point3F pos{0, 10, 0}, vel{0, 0, 0};
    assert(!ItemPhysics::step(pos, vel, params, ground));
    assert(near(vel.y, -0.64f));
    assert(near(pos.y, 10.0f - 0.64f * 0.032f));
    params.gravityMod = 0.5f;
    vel = {0, 0, 0};
    ItemPhysics::step(pos, vel, params, ground);
    assert(near(vel.y, -0.32f));
    params.gravityMod = 1.0f;

    // PhysicalZone gravity and appliedForce use the item's datablock mass.
    params.gravityMod = 0.5f;
    params.mass = 2.0f;
    params.appliedForce = {4.0f,2.0f,0.0f};
    vel = {0,0,0};
    ItemPhysics::updateVelocity(vel,params,-20.0f,ItemPhysics::TickSeconds);
    assert(near(vel.x,0.064f));
    assert(near(vel.y,-0.288f));
    params.gravityMod = 1.0f;
    params.mass = 1.0f;
    params.appliedForce = {};

    // maxVelocity pulls back 10% of the excess over 1.05 x max.
    params.maxVelocity = 10.0f;
    pos = {0, 100, 0};
    vel = {20, 0.64f, 0};
    ItemPhysics::step(pos, vel, params, ground);
    assert(near(vel.x, 20.0f - 20.0f * (1.0f - 10.0f / 20.0f) * 0.1f, 1e-3f));
    params.maxVelocity = -1.0f;

    // Dropped onto the ground it bounces less each time and comes to rest.
    pos = {0, 1, 0};
    vel = {2, 0, 0};
    bool rest = false;
    for (int i = 0; i < 400 && !rest; ++i) rest = ItemPhysics::step(pos, vel, params, ground);
    assert(rest);
    assert(vel.x == 0.0f && vel.y == 0.0f && vel.z == 0.0f);
    assert(pos.y >= 0.0f && pos.y < 0.05f);

    // Sticky items stop at the first contact.
    params.sticky = true;
    pos = {0, 0.01f, 0};
    vel = {0, -5, 0};
    assert(ItemPhysics::step(pos, vel, params, ground));

    // A centre ray misses this wall during the tick, while the moving box's
    // front corner reaches it and is stopped by the swept-box samples.
    params.sticky = false;
    params.gravityMod = 0.0f;
    params.friction = 0.0f;
    params.elasticity = 0.0f;
    params.halfExtents = {};
    pos = {0,10,0};
    vel = {30,0,0};
    assert(!ItemPhysics::step(pos,vel,params,wallX));
    assert(near(pos.x,0.96f));
    params.halfExtents = {0.5f,0.5f,0.5f};
    pos = {0,10,0};
    vel = {30,0,0};
    assert(ItemPhysics::step(pos,vel,params,wallX));
    assert(pos.x < 0.5f && near(vel.x,0.0f));
    return 0;
}
