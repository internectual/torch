#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include "core/math.h"

namespace HudNavProjection {

// renderXYProjection applies to edge indicators, not to the normal 3D
// projection. Bearing uses the horizontal world plane (Torch's X/Z).
inline Point2F planarEdgeDirection(Point3F direction, Point3F cameraForward, Point2F fallback) {
    if (std::hypot(cameraForward.x, cameraForward.z) < 1e-4f) return fallback;
    const Point2F ray{
        -cameraForward.z * direction.x + cameraForward.x * direction.z,
        -(cameraForward.x * direction.x + cameraForward.z * direction.z)
    };
    return std::isfinite(ray.x) && std::isfinite(ray.y) &&
        (std::abs(ray.x) > 1e-4f || std::abs(ray.y) > 1e-4f) ? ray : fallback;
}

// Retail's XY edge bearing keeps the full angle from the camera's forward
// vector. Projection onto the camera's XY plane only selects left or right.
// A high target near the forward axis can therefore pin to the side even
// though its horizontal world bearing is nearly straight ahead.
inline Point2F stockEdgeDirection(const float (&m)[4][4], Point3F direction, Point2F fallback) {
    const auto along = [&](int row) {
        const float len = std::hypot(m[row][0], m[row][1], m[row][2]);
        return len > 1e-6f ? (m[row][0] * direction.x + m[row][1] * direction.y +
                             m[row][2] * direction.z) / len : 0.0f;
    };
    const float side = along(0), up = along(1), ahead = along(3);
    const float across = std::hypot(side, up);
    if (!std::isfinite(across) || !std::isfinite(ahead) ||
        (across < 1e-4f && std::abs(ahead) < 1e-4f)) return fallback;
    return {std::copysign(across, side), -ahead};
}

// Intersect a direction from the centre with the inset rectangle. Components
// are in screen-space units; positive Y points toward the bottom of the HUD.
inline Point2F edgePoint(Point2F ray, Point2F halfExtent, float margin) {
    const float width = halfExtent.x - margin, height = halfExtent.y - margin;
    if (width <= 0.0f || height <= 0.0f) return halfExtent;
    const float along = std::max(std::abs(ray.x) / width, std::abs(ray.y) / height);
    if (!std::isfinite(along) || along < 1e-6f) return {halfExtent.x, halfExtent.y + height};
    return {halfExtent.x + ray.x / along, halfExtent.y + ray.y / along};
}

struct MarkerPoint {
    Point2F raw;
    Point2F position;
    bool edge;
};

// Front-facing markers in view stay perspective projected. Only a marker
// eligible for the rim can use the separate XY edge projection.
inline std::optional<MarkerPoint> projectMarker(const float (&m)[4][4],
        Point3F world, Point3F eye, Point3F forward, Point2F extent, float margin,
        bool allowRear, bool renderEdges, bool useXY, bool rayToRim, bool stockEdges = false) {
    const Point2F half{extent.x * 0.5f, extent.y * 0.5f};
    if (half.x <= margin || half.y <= margin) return std::nullopt;
    auto clip = [&](int row) {
        return m[row][0] * world.x + m[row][1] * world.y +
               m[row][2] * world.z + m[row][3];
    };
    constexpr float near = 0.1f;
    const float depth = clip(3);
    if (!std::isfinite(depth) || (depth <= near && !allowRear)) return std::nullopt;
    const float denominator = std::max(std::abs(depth), near);
    Point2F ray{clip(0) / denominator * half.x, -clip(1) / denominator * half.y};
    if (!std::isfinite(ray.x) || !std::isfinite(ray.y)) return std::nullopt;
    const Point2F raw{half.x + ray.x, half.y + ray.y};
    const bool outside = std::abs(ray.x) > half.x || std::abs(ray.y) > half.y;
    const bool behind = depth <= near;
    const bool edge = behind || outside;
    if (edge && !renderEdges) return std::nullopt;
    Point2F position = raw;
    if (edge) {
        const Point3F delta{world.x - eye.x, world.y - eye.y, world.z - eye.z};
        if (useXY) {
            ray = stockEdges ? stockEdgeDirection(m, delta, ray)
                             : planarEdgeDirection(delta, forward, ray);
            position = edgePoint(ray, half, margin);
        } else if (stockEdges) {
            // Measured in stock with both front-offscreen and shallow rear
            // targets: project unit direction onto the camera's horizontal
            // FOV plane, then clamp the two screen coordinates independently.
            // Dividing by signed camera depth directly makes oblique
            // rear markers jump vertically as they approach the eye plane.
            const float cotHalfFov = std::hypot(m[0][0], m[0][1], m[0][2]);
            const float radialDepth = std::hypot(delta.x, delta.y, delta.z) *
                cotHalfFov / std::hypot(1.0f, cotHalfFov);
            if (std::isfinite(radialDepth) && radialDepth > 1e-6f)
                ray = {clip(0) / radialDepth * half.x, -clip(1) / radialDepth * half.y};
            position = {half.x + ray.x, half.y + ray.y};
            if (std::abs(ray.x) < half.x - margin && std::abs(ray.y) < half.y - margin)
                position = edgePoint(ray, half, margin);
        } else if (rayToRim || (behind && !outside)) {
            position = edgePoint(ray, half, margin);
        }
    }
    position.x = std::clamp(position.x, margin, extent.x - margin);
    position.y = std::clamp(position.y, margin, extent.y - margin);
    return MarkerPoint{raw, position, edge};
}

} // namespace HudNavProjection
