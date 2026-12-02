#pragma once
// A player's first-person view drawn into the world: a rectangle ("screen") held
// in front of the eye, edges running back to the eye, and a reticle at the
// exact centre of the screen, which is the point the player is aiming along.
//
// Client-local and drawn only when hook.render.view_screens is on. Everything is
// in the renderer's Y-up world space. The horizontal FOV matches Torque's.
#include "core/math.h"

#include <array>
#include <cmath>
#include <vector>

namespace ViewScreen {

struct Screen {
    bool valid = false;
    Point3F eye{};
    Point3F center{};                 // reticle: eye + aim * distance
    std::array<Point3F, 4> corner{};  // top-left, top-right, bottom-right, bottom-left
};

inline Screen build(const Point3F& eye, const Point3F& aim, float horizontalFovDeg, float aspect, float distance) {
    Screen s;
    const float len = std::sqrt(aim.x * aim.x + aim.y * aim.y + aim.z * aim.z);
    if (!std::isfinite(len) || len < 1e-6f || !std::isfinite(eye.x) || !std::isfinite(eye.y) ||
        !std::isfinite(eye.z) || !(distance > 0.0f) || !(aspect > 0.0f) ||
        !(horizontalFovDeg > 1.0f && horizontalFovDeg < 179.0f))
        return s;
    const Point3F f{aim.x / len, aim.y / len, aim.z / len};
    // right = forward x worldUp; looking straight up or down has no horizon, so pick +X.
    Point3F r{-f.z, 0.0f, f.x};
    float rl = std::sqrt(r.x * r.x + r.z * r.z);
    if (rl < 1e-4f) { r = {1.0f, 0.0f, 0.0f}; rl = 1.0f; }
    r = {r.x / rl, r.y / rl, r.z / rl};
    const Point3F u{r.y * f.z - r.z * f.y, r.z * f.x - r.x * f.z, r.x * f.y - r.y * f.x};  // r x f
    const float halfW = distance * std::tan(horizontalFovDeg * 0.5f * 3.14159265f / 180.0f);
    const float halfH = halfW / aspect;
    s.eye = eye;
    s.center = {eye.x + f.x * distance, eye.y + f.y * distance, eye.z + f.z * distance};
    const float sx[4] = {-1, 1, 1, -1}, sy[4] = {1, 1, -1, -1};
    for (int i = 0; i < 4; ++i)
        s.corner[i] = {s.center.x + r.x * halfW * sx[i] + u.x * halfH * sy[i],
                       s.center.y + r.y * halfW * sx[i] + u.y * halfH * sy[i],
                       s.center.z + r.z * halfW * sx[i] + u.z * halfH * sy[i]};
    s.valid = true;
    return s;
}

// The observer's own camera sits inside a first-person view; drawing that
// player's screen would put it across the observer's face.
inline bool cameraInsideView(const Point3F& camera, const Point3F& eye, float radius = 1.5f) {
    const float dx = camera.x - eye.x, dy = camera.y - eye.y, dz = camera.z - eye.z;
    return dx * dx + dy * dy + dz * dz < radius * radius;
}

// A compass tape across the top of a screen: one tick per `stepDeg` of heading inside
// +-span/2 degrees of the aim. x runs -1 (left edge) to 1 (right edge). level 2 is
// north, 1 is east/south/west, 0 is every other tick.
struct Tick { float x; int level; };
inline std::vector<Tick> headingTicks(float headingDeg, float spanDeg = 90.0f, float stepDeg = 15.0f) {
    std::vector<Tick> ticks;
    if (!std::isfinite(headingDeg) || !(spanDeg > 0.0f) || !(stepDeg > 0.0f)) return ticks;
    const float half = spanDeg * 0.5f;
    const float first = std::ceil((headingDeg - half) / stepDeg);
    for (float k = first; k * stepDeg <= headingDeg + half + 1e-3f; k += 1.0f) {
        const float deg = k * stepDeg;
        const float wrapped = deg - 360.0f * std::floor(deg / 360.0f);  // 0..360
        const int quarter = (int)std::lround(wrapped / 90.0f);
        const bool cardinal = std::fabs(wrapped - 90.0f * quarter) < 1e-3f;
        ticks.push_back({(deg - headingDeg) / half, !cardinal ? 0 : (quarter % 4 == 0 ? 2 : 1)});
    }
    return ticks;
}

}  // namespace ViewScreen
