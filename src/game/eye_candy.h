#pragma once
// The t2launch hook's client "eye candy", for scripts written against it
// (tests/hudBarDemo.cs, DOOMHud.vl2): HUD bars that store their fill and can
// fill vertically or in reverse (the Linux port of the Windows l33thax patch),
// a small radar, and a rotating sky box. These are the pure parts; the
// renderer and engine apply them.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace EyeCandy {

// HudBarBaseCtrl::onRender: the fill length is the bar's length times the
// value, truncated, and never exactly 1.
inline int32_t barFillLength(int32_t length, float value) {
    const int32_t fill = (int32_t)((long double)length * value);
    return fill == 1 ? 2 : fill;
}

struct BarRect { int32_t x = 0, y = 0, width = 0, height = 0; };

// The fill rectangle in a bar's subRegion (x y width height, already moved to
// the screen). verticalFill fills bottom to top. flipVertical and
// flipHorizontal (inherited from HudBitmapCtrl): the flip along the fill
// reverses it (a vertical bar fills from the top, a horizontal one from the
// right); the flip across the fill inverts the bar, which then shows
// 1 - value. Bars that leave all three at 0 fill left to right as stock.
inline BarRect barFillRect(int32_t x, int32_t y, int32_t width, int32_t height, float value,
                           bool vertical, bool flipVertical, bool flipHorizontal) {
    const bool reverse = vertical ? flipVertical : flipHorizontal;
    if (vertical ? flipHorizontal : flipVertical)
        value = value >= 1.0f ? 0.0f : value <= 0.0f ? 1.0f : 1.0f - value;
    BarRect rect{x, y, width, height};
    if (vertical) {
        const int32_t fill = barFillLength(height, value);
        rect.y = reverse ? y : y + height - fill;
        rect.height = fill;
    } else {
        const int32_t fill = barFillLength(width, value);
        rect.x = reverse ? x + width - fill : x;
        rect.width = fill;
    }
    return rect;
}

// A player's heat signature (0..1, what HudHeat shows): it rises while the
// player jets and decays otherwise, at the armor's heatIncreasePerSec and
// heatDecayPerSec (1/3 and 1/4 for every retail armor).
inline float stepHeat(float heat, bool jetting, float seconds,
                      float increasePerSec = 1.0f / 3.0f, float decayPerSec = 1.0f / 4.0f) {
    if (!(seconds > 0.0f)) return std::clamp(heat, 0.0f, 1.0f);
    heat += jetting ? increasePerSec * seconds : -decayPerSec * seconds;
    return std::clamp(heat, 0.0f, 1.0f);
}

// The radar: a disc of this radius centred this far from PlayGui's
// bottom-left corner, covering this many metres, heading up.
constexpr float RadarRadius = 74.0f;
constexpr float RadarInset = 104.0f;
constexpr float RadarRange = 600.0f;

// A world offset (east, north) turned so a heading (radians clockwise from
// north, as cos and sin) points up: right and forward. With -sin it turns
// back.
inline void radarRotate(float east, float north, float cosHeading, float sinHeading,
                        float& right, float& forward) {
    right = east * cosHeading - north * sinHeading;
    forward = east * sinHeading + north * cosHeading;
}

enum class RadarMarker { Teammate, Enemy, Waypoint };

// A world offset (Torque x east, y north) to a point on the radar; false when
// it is outside the range.
inline bool radarProject(float dx, float dy, float range, float cx, float cy, float radius,
                         float& outX, float& outY) {
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(range) || range <= 0.0f ||
        !std::isfinite(radius) || radius <= 0.0f) return false;
    const float nx = dx / range, ny = dy / range;
    if (nx * nx + ny * ny > 1.0f) return false;
    outX = cx + nx * radius;
    outY = cy - ny * radius;
    return std::isfinite(outX) && std::isfinite(outY);
}

// $pref::skyRotationSpeed in radians per second: a number in [-20, 20];
// anything else is 0, no rotation.
inline bool parseSkyRotationSpeed(const std::string& text, float& speed) {
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end || !std::isfinite(value) || value < -20.0f || value > 20.0f)
        return false;
    speed = value;
    return true;
}

inline float skyRotationSpeed(const std::string& text) {
    float speed = 0.0f;
    parseSkyRotationSpeed(text, speed);
    return speed;
}

// The sky box's angle about the vertical axis. It advances by wall-clock
// time (at most a quarter second per frame) and holds while the speed is 0.
struct SkyRotation {
    float angle = 0.0f;
    double lastTime = -1.0;

    void advance(float speed, double now) {
        if (speed == 0.0f || lastTime < 0.0 || now < lastTime) {
            lastTime = speed == 0.0f ? -1.0 : now;
            return;
        }
        const double elapsed = std::min(now - lastTime, 0.25);
        lastTime = now;
        constexpr float pi = 3.14159265358979323846f, tau = 2.0f * pi;
        angle += speed * (float)elapsed;
        angle = std::remainder(angle, tau);
    }
};

} // namespace EyeCandy
