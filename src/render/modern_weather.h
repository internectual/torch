#pragma once
#include "core/math.h"
#include <algorithm>
#include <cmath>

namespace ModernWeather {
inline constexpr float FlashDuration = 0.22f;

// Stock PrecipitationData types: rain = 0, snow = 1, sand = 2.
inline float rainCoverage(bool active, bool visible, int type, float percentage) {
    return active && visible && type == 0 && std::isfinite(percentage)
        ? std::clamp(percentage, 0.0f, 1.0f) : 0.0f;
}

inline float flashEnvelope(float age) {
    if (!std::isfinite(age) || age < 0.0f || age >= FlashDuration) return 0.0f;
    const float left = 1.0f - age / FlashDuration;
    return left * left;
}

inline Point3F strikeOrigin(Point3F center, Point3F extent, float x, float y) {
    // Network coordinates are normalized in the storm's world-space XY box;
    // their Y points in the opposite direction of renderer Z.
    return {center.x + (std::clamp(x, 0.0f, 1.0f) - 0.5f) * extent.x,
            center.y,
            center.z - (std::clamp(y, 0.0f, 1.0f) - 0.5f) * extent.y};
}

inline float flashFalloff(Point3F origin, Point3F camera, float radius) {
    const float dx = origin.x - camera.x, dy = origin.y - camera.y, dz = origin.z - camera.z;
    const float x = std::max(0.0f, 1.0f - (dx*dx + dy*dy + dz*dz) / (radius*radius));
    return x*x;
}
} // namespace ModernWeather
