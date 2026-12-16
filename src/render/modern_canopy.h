#pragma once
#include "core/math.h"
#include <algorithm>
#include <cmath>
#include <string_view>

namespace ModernCanopy {
inline constexpr char preference[] = "$pref::Torch::ModernCanopies";

inline bool pathIs(std::string_view path, std::string_view expected) {
    return path.size() == expected.size() &&
        std::equal(path.begin(), path.end(), expected.begin(), [](char c, char e) {
            if (c == '\\') c = '/';
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            return c == e;
        });
}

inline bool nativeLushTree(std::string_view path) {
    // These stock DTS files have separate trunk and masked branch meshes.
    // Other Borg assets include rocks, shrubs and aquatics.
    return pathIs(path, "shapes/borg15.dts") || pathIs(path, "shapes/borg16.dts") ||
           pathIs(path, "shapes/borg17.dts") || pathIs(path, "shapes/borg18.dts") ||
           pathIs(path, "shapes/borg19.dts");
}

inline bool nativeFoliageSlot(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    if (slash != path.npos) path.remove_prefix(slash + 1);
    const auto dot = path.find_last_of('.');
    if (dot != path.npos) path = path.substr(0, dot);
    // The DTS loader can strip the retail terrain/skin suffix ("C")
    // from the material name after resolving its stock texture.
    return pathIs(path, "oldwoodbranch") || pathIs(path, "oldwoodbranchc") ||
           pathIs(path, "oldwoodbranch2") || pathIs(path, "oldwoodbranch2c") ||
           pathIs(path, "branch4") || pathIs(path, "branch5");
}

inline bool allowed(bool modern, bool requested, bool commander, bool live) {
    return modern && requested && !commander && !live;
}

// Original DTS bounds in the actual render transform, including authored
// scale and tilt. The last two components describe base Y and inverse height.
inline ColorF drawParams(const MatrixF& model, Point3F lo, Point3F hi) {
    if (lo.x > hi.x || lo.y > hi.y || lo.z > hi.z) return {};
    const Point3F half{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
    const Point3F center{lo.x + half.x, lo.y + half.y, lo.z + half.z};
    const float y = model.transform(center).y;
    const float radius = std::fabs(model.m[1][0]) * half.x + std::fabs(model.m[1][1]) * half.y +
                         std::fabs(model.m[1][2]) * half.z;
    const float height = radius * 2.0f;
    if (!std::isfinite(y) || !std::isfinite(height) || height < 0.1f) return {};

    return {0, 0, y - radius, 1.0f / height};
}

// Match MapGenius's downwind convention and speed response. The returned
// components are world X, world Z and strength.
inline Point3F windParams(Point3F wind) {
    const float speed = std::hypot(wind.x, wind.z);
    if (!std::isfinite(speed) || speed <= 0.0f) return {};
    return {-wind.x / speed, -wind.z / speed, speed / (2.5f + speed)};
}
}
