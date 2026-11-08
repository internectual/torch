// The t2launch hook's HUD bar layout, radar projection and sky rotation.
#include "game/eye_candy.h"
#include <cassert>
#include <cmath>

using namespace EyeCandy;

static bool same(const BarRect& r, int x, int y, int w, int h) {
    return r.x == x && r.y == y && r.width == w && r.height == h;
}

int main() {
    // Stock: left to right, truncated, never one pixel.
    assert(barFillLength(100, 0.5f) == 50);
    assert(barFillLength(100, 0.019f) == 2);
    assert(barFillLength(100, 0.0f) == 0);
    assert(same(barFillRect(10, 20, 100, 8, 0.25f, false, false, false), 10, 20, 25, 8));
    // flipHorizontal on a horizontal bar fills from the right.
    assert(same(barFillRect(10, 20, 100, 8, 0.25f, false, false, true), 85, 20, 25, 8));
    // flipVertical on a horizontal bar inverts it.
    assert(same(barFillRect(10, 20, 100, 8, 0.25f, false, true, false), 10, 20, 75, 8));
    // verticalFill fills from the bottom; flipVertical from the top.
    assert(same(barFillRect(0, 0, 40, 300, 0.5f, true, false, false), 0, 150, 40, 150));
    assert(same(barFillRect(0, 0, 40, 300, 0.5f, true, true, false), 0, 0, 40, 150));
    // flipHorizontal on a vertical bar inverts it; both flips: inverted, from the top.
    assert(same(barFillRect(0, 0, 40, 300, 0.2f, true, false, true), 0, 60, 40, 240));
    assert(same(barFillRect(0, 0, 40, 300, 0.2f, true, true, true), 0, 0, 40, 240));
    // Inverting full and empty.
    assert(same(barFillRect(0, 0, 40, 300, 1.0f, true, false, true), 0, 300, 40, 0));
    assert(same(barFillRect(0, 0, 40, 300, 0.0f, true, false, true), 0, 0, 40, 300));

    // Heat rises at 1/3 per second while jetting, decays at 1/4, stays in 0..1.
    assert(std::fabs(stepHeat(0.0f, true, 1.5f) - 0.5f) < 1e-6f);
    assert(std::fabs(stepHeat(0.5f, false, 1.0f) - 0.25f) < 1e-6f);
    assert(stepHeat(0.9f, true, 2.0f) == 1.0f);
    assert(stepHeat(0.1f, false, 2.0f) == 0.0f);
    assert(stepHeat(0.4f, true, 0.0f) == 0.4f);

    // Radar: north is up, east is right, outside the range is dropped.
    float x = 0, y = 0;
    assert(radarProject(0, 300, 600, 100, 100, 74, x, y) && x == 100 && y == 63);
    assert(radarProject(600, 0, 600, 100, 100, 74, x, y) && x == 174 && y == 100);
    assert(!radarProject(500, 500, 600, 100, 100, 74, x, y));
    assert(!radarProject(NAN, 0, 600, 100, 100, 74, x, y));

    // Heading-up rotation: facing east, east is forward and north is left.
    float right = 0, forward = 0;
    radarRotate(10, 0, 0, 1, right, forward);
    assert(std::fabs(right) < 1e-6f && std::fabs(forward - 10) < 1e-6f);
    radarRotate(0, 10, 0, 1, right, forward);
    assert(std::fabs(right + 10) < 1e-6f && std::fabs(forward) < 1e-6f);
    // And back.
    float east = 0, north = 0;
    radarRotate(right, forward, 0, -1, east, north);
    assert(std::fabs(east) < 1e-6f && std::fabs(north - 10) < 1e-6f);

    // $pref::skyRotationSpeed parsing.
    assert(skyRotationSpeed("0.2") == 0.2f);
    assert(skyRotationSpeed("-1") == -1.0f);
    assert(skyRotationSpeed("") == 0.0f);
    assert(skyRotationSpeed("abc") == 0.0f);
    assert(skyRotationSpeed("0.2x") == 0.0f);
    assert(skyRotationSpeed("21") == 0.0f);

    // Rotation advances by elapsed time, caps a long frame, holds at 0.
    SkyRotation sky;
    sky.advance(1.0f, 10.0);
    assert(sky.angle == 0.0f);
    sky.advance(1.0f, 10.1);
    assert(std::fabs(sky.angle - 0.1f) < 1e-5f);
    sky.advance(1.0f, 15.0);
    assert(std::fabs(sky.angle - 0.35f) < 1e-5f);
    sky.advance(0.0f, 16.0);
    assert(std::fabs(sky.angle - 0.35f) < 1e-5f);
    sky.advance(1.0f, 20.0);
    sky.advance(1.0f, 20.1);
    assert(std::fabs(sky.angle - 0.45f) < 1e-5f);
    // It stays within one turn.
    for (int i = 0; i < 100; ++i) sky.advance(20.0f, 20.1 + 0.25 * (i + 1));
    assert(sky.angle >= -3.1416f && sky.angle <= 3.1416f);
    return 0;
}
