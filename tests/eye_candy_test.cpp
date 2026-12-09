// The t2launch hook's HUD bar layout, radar projection and sky rotation.
#include "game/eye_candy.h"
#include "render/modern_lighting.h"
#include "render/modern_weather.h"
#include "render/modern_ground_cover.h"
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
    float speed = 1.0f;
    assert(!parseSkyRotationSpeed("nan", speed) && speed == 1.0f);
    assert(parseSkyRotationSpeed("0", speed) && speed == 0.0f);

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
    // The optional cloud shadow uses the stock cloud scroll scale, is world
    // anchored, fades at low sun, and disappears for zero storm opacity.
    using ModernLighting::cloudProjection;
    using ModernLighting::sceneSeconds;
    assert(sceneSeconds(false, false, 9.0f, 2.0f) == 9.0f);
    assert(sceneSeconds(true, true, 9.0f, 2.0f) == 9.0f);
    assert(sceneSeconds(true, false, 9.0f, 2.0f) == 2.0f);
    assert(sceneSeconds(true, false, 11.0f, 2.0f) == 2.0f);
    assert(sceneSeconds(true, false, 13.0f, 1.0f) == 1.0f);
    auto cloud = cloudProjection({0.25f, 0.5f, -0.25f}, 0.0f, 1.0f,
                                 0.02f, 0.35f, 500.0f, 50.0f, 1.0f, 2.0);
    assert(cloud.strength == 0.38f && cloud.plane.r == 0.5f && cloud.plane.g == -0.5f);
    assert(cloud.plane.b > 50.0f && cloud.plane.a > 0.0f);
    assert(std::fabs(cloud.offset.x - 0.25f) < 1e-6f && cloud.offset.y == 0.0f);
    const auto backwardWind = cloudProjection({0, 1, 0}, 1.0f, 0.0f,
                                               0.02f, 0.35f, 500.0f, 50.0f, 0.5f, 2.0);
    assert(backwardWind.strength == 0.19f && std::fabs(backwardWind.offset.y - 0.75f) < 1e-6f);
    assert(cloudProjection({1, 0.1f, 0}, 0, 0, 1, 0.35f, 500, 50, 1, 0).strength < 0.1f);
    assert(cloudProjection({1, 0.05f, 0}, 0, 0, 1, 0.35f, 500, 50, 1, 0).strength == 0);
    assert(cloudProjection({0, 1, 0}, 0, 0, 1, 0.35f, 500, 50, 0, 0).strength == 0);
    using ModernWeather::rainCoverage;
    assert(rainCoverage(true, true, 0, 0.5f) == 0.5f);
    assert(rainCoverage(true, false, 0, 1.0f) == 0.0f);
    assert(rainCoverage(false, true, 0, 1.0f) == 0.0f);
    assert(rainCoverage(true, true, 1, 1.0f) == 0.0f);
    assert(rainCoverage(true, true, 2, 1.0f) == 0.0f);
    const Point3F hit = ModernWeather::strikeOrigin({10,20,30}, {100,120,200}, 0, 1);
    assert(hit.x == -40 && hit.y == 20 && hit.z == -30);
    assert(ModernWeather::flashEnvelope(0) == 1.0f);
    assert(ModernWeather::flashEnvelope(0.11f) == 0.25f);
    assert(ModernWeather::flashEnvelope(0.22f) == 0.0f);
    assert(ModernWeather::flashEnvelope(-0.01f) == 0.0f);
    assert(ModernWeather::flashFalloff({0,0,0}, {100,0,0}, 100) == 0.0f);
    assert(GroundCover::allowed(true, true, false, false));
    assert(!GroundCover::allowed(true, true, false, true));
    assert(!GroundCover::allowed(true, true, true, false));
    assert(!GroundCover::allowed(false, true, false, false));
    assert(!GroundCover::allowed(true, false, false, false));
    const auto mission = GroundCover::missionSeed("RiverDance");
    assert(mission == GroundCover::missionSeed("missions/RIVERDANCE.MIS"));
    assert(mission != GroundCover::missionSeed("Katabatic"));
    uint32_t tileA = GroundCover::tileSeed(mission, -4, 9), tileB = tileA;
    for (int z = 0; z < GroundCover::samplesPerAxis; ++z) {
        for (int x = 0; x < GroundCover::samplesPerAxis; ++x) {
            const auto a = GroundCover::candidate(tileA, -4, 9, x, z);
            const auto b = GroundCover::candidate(tileB, -4, 9, x, z);
            assert(a.x == b.x && a.z == b.z && a.pick == b.pick);
            assert(a.x >= -128.0f && a.x < -96.0f && a.z >= 288.0f && a.z < 320.0f);
        }
    }
    return 0;
}
