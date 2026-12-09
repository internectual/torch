#pragma once

#include "core/math.h"
#include <algorithm>
#include <cmath>

namespace ModernLighting {

// Offline replay effects follow the recording, not the engine clock (which
// still ticks while a recording is paused). Keep the existing live/local
// clock for everything else.
inline constexpr float sceneSeconds(bool playingDemo, bool live, float gameSeconds, float demoSeconds) {
    return playingDemo && !live ? demoSeconds : gameSeconds;
}

struct CloudProjection {
    ColorF plane{};  // X/Z sun slope, world height, inverse texture period
    Point3F offset{};
    float strength = 0.0f;
};

// A world-anchored approximation of the nearest stock cloud sheet. Use the
// same wind axes, scroll units, and mission clock as the sky dome, so pausing
// or seeking a demo doesn't advance the shadow independently of its clouds.
inline CloudProjection cloudProjection(Point3F sun, float windX, float windY,
                                       float speed, float layerHeight, float visibleDistance,
                                       float terrainTop, float opacity, double seconds) {
    if (!std::isfinite(sun.y) || sun.y <= 0.08f || !std::isfinite(sun.x) ||
        !std::isfinite(sun.z) || !std::isfinite(layerHeight) || !std::isfinite(terrainTop) ||
        !std::isfinite(opacity) || opacity <= 0.0f || !std::isfinite(speed) ||
        !std::isfinite(seconds) || !std::isfinite(windX) || !std::isfinite(windY)) return {};
    const float radius = 0.95f * (std::isfinite(visibleDistance) && visibleDistance > 0.0f
                                      ? visibleDistance : 500.0f);
    const float cloudHeight = terrainTop + std::max(24.0f, radius * std::clamp(layerHeight, 0.05f, 1.0f));
    const float length = std::hypot(windX, windY);
    const double scroll = (double)speed * seconds * 31.25;
    if (!std::isfinite(scroll)) return {};
    const auto wrap = [](double x) { return (float)(x - std::floor(x)); };
    const float lowSunFade = std::clamp((sun.y - 0.08f) / 0.18f, 0.0f, 1.0f);
    return {{sun.x / sun.y, sun.z / sun.y, cloudHeight, 1.0f / std::max(24.0f, radius * 0.5f)},
            {wrap((length > 0.0f ? windY / length : 1.0f) * scroll),
             wrap((length > 0.0f ? -windX / length : 0.0f) * scroll), 0.0f},
            0.38f * std::clamp(opacity, 0.0f, 1.0f) * lowSunFade};
}

}  // namespace ModernLighting
