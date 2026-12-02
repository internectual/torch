#pragma once
// Conservative view-frustum rejection for static world objects.
//
// Client-local only: it decides what the renderer skips, never what the
// simulation or the network sees. Reuses TerrainClip::Frustum (six planes from
// projection * view) and tests the sphere's bounding cube, which can only err
// toward drawing.
#include "core/math.h"
#include "render/terrain_clip.h"

#include <algorithm>
#include <cmath>

namespace ObjectCull {

// WorldObject::boundsRadius is the farthest raw mesh vertex from the model
// origin. Node transforms, scale and animation can push geometry past it, so
// widen it before testing.
inline float paddedRadius(float boundsRadius, float maxScale) {
    const float scale = std::isfinite(maxScale) ? std::max(1.0f, std::fabs(maxScale)) : 1.0f;
    return boundsRadius * scale * 1.5f + 8.0f;
}

inline bool outsideSphere(const TerrainClip::Frustum& frustum, const Point3F& center, float radius) {
    if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z) ||
        !std::isfinite(radius) || radius < 0.0f)
        return false;  // never hide something we cannot reason about
    return frustum.outside({center.x - radius, center.y - radius, center.z - radius},
                           {center.x + radius, center.y + radius, center.z + radius});
}

} // namespace ObjectCull
