#pragma once

#include "core/math.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>

namespace ModernInterior {

// Stock DIF materials identify lamp lenses by these numbered families.
// Don't infer emission from an arbitrary bright texture or an ordinary
// material containing words such as "light", "white", or "lamp".
inline bool fixtureMaterial(std::string_view path) {
    const size_t slash = path.find_last_of("/\\");
    if (slash != std::string_view::npos) path.remove_prefix(slash + 1);
    const size_t dot = path.find('.');
    if (dot != std::string_view::npos) path = path.substr(0, dot);
    std::string stem(path);
    for (auto& c : stem) c = (char)std::tolower((unsigned char)c);
    std::string_view name(stem);
    const size_t prefix = name.find('_');
    if (prefix == std::string_view::npos || prefix != 2) return false;
    name.remove_prefix(prefix + 1);
    for (std::string_view family : {"elig", "ilig", "itelig", "ihalig", "neflig"}) {
        if (!name.starts_with(family)) continue;
        name.remove_prefix(family.size());
        if (name.size() < 2 || name[0] < '0' || name[0] > '9' ||
            name[1] < '0' || name[1] > '9') return false;
        name.remove_prefix(2);
        if (!name.empty() && name.front() >= 'a' && name.front() <= 'z')
            name.remove_prefix(1);
        return name.empty() || name == "_nd";
    }
    return false;
}

// Modest one-bounce approximation from known terrain albedo and its baked
// sun factor. The alpha component is ground height for the receiver falloff.
inline ColorF terrainBounce(Point3F ground, float height, float direct,
                            ColorF sun, ColorF ambient) {
    direct = std::clamp(direct, 0.0f, 1.0f);
    const auto channel = [direct](float albedo, float sunValue, float ambientValue) {
        return 0.30f * std::clamp(albedo, 0.0f, 1.0f) *
            std::clamp(direct * sunValue + ambientValue, 0.0f, 1.0f);
    };
    return {channel(ground.x, sun.r, ambient.r), channel(ground.y, sun.g, ambient.g),
            channel(ground.z, sun.b, ambient.b), height};
}

} // namespace ModernInterior
