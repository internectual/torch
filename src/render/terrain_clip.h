#pragma once

#include "core/math.h"

#include <array>
#include <cmath>

namespace TerrainClip {

// Mirrors the terrain fragment shader's radial discard guard. Mapper and
// Commander pass fogEnabled=false and always keep the distance clipping off.
inline double fogCullRadiusSquared(bool fogEnabled, float start, float end) {
    if (!fogEnabled || !std::isfinite(start) || !std::isfinite(end) ||
        start < 0 || end <= start)
        return 0;
    const double radius = static_cast<double>(end) + 0.125;
    return radius * radius;
}

inline bool outsideFog(const Point3F& camera, const Point3F& lo,
                       const Point3F& hi, double radiusSquared) {
    if (!(radiusSquared > 0)) return false;
    const auto gap = [](float eye, float a, float b) -> double {
        if (eye < a) return static_cast<double>(a) - eye;
        if (eye > b) return static_cast<double>(eye) - b;
        return 0;
    };
    const double x = gap(camera.x, lo.x, hi.x);
    const double y = gap(camera.y, lo.y, hi.y);
    const double z = gap(camera.z, lo.z, hi.z);
    return x*x + y*y + z*z > radiusSquared;
}

// Plane p is inside where p dot (x,y,z,1) is nonnegative. The AABB
// support vertex is sufficient to reject a whole tile without clipping
// any of its individual triangles.
class Frustum {
public:
    explicit Frustum(const float (&clip)[4][4]) {
        for (int axis = 0; axis < 3; ++axis) {
            for (int side = 0; side < 2; ++side) {
                auto& p = planes[axis*2 + side];
                const float sign = side ? -1.0f : 1.0f;
                for (int i = 0; i < 4; ++i) p[i] = clip[3][i] + sign * clip[axis][i];
                const float n = std::hypot(p[0], p[1], p[2]);
                if (!std::isfinite(n) || n <= 0 || !std::isfinite(p[3])) p = {};
                else for (float& c : p) c /= n;
            }
        }
    }

    bool outside(const Point3F& lo, const Point3F& hi) const {
        for (const auto& p : planes) {
            const float x = p[0] >= 0 ? hi.x : lo.x;
            const float y = p[1] >= 0 ? hi.y : lo.y;
            const float z = p[2] >= 0 ? hi.z : lo.z;
            // Retain tiles touching the plane, including the one-centimetre
            // margin for interpolation and float matrix rounding.
            if (p[0]*x + p[1]*y + p[2]*z + p[3] < -0.01f) return true;
        }
        return false;
    }

private:
    std::array<std::array<float, 4>, 6> planes{};
};

} // namespace TerrainClip
