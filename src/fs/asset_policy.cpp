#include "fs/asset_policy.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace TorchAssets {

bool isOriginalRuntimePath(std::string_view path) {
    // These directories are produced by Torch or conversion tools, not by a
    // stock Tribes 2 installation. Keep the check case-insensitive because
    // the original game is commonly run from a case-insensitive filesystem.
    size_t componentStart = 0;
    while (componentStart <= path.size()) {
        const size_t slash = path.find('/', componentStart);
        const auto component = path.substr(componentStart,
            slash == std::string_view::npos ? path.size() - componentStart : slash - componentStart);
        std::string folded(component);
        std::transform(folded.begin(), folded.end(), folded.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (folded == "generated" || folded == "converted" || folded == "cache" ||
            folded == "glb" || folded == "output") return false;
        if (slash == std::string_view::npos) break;
        componentStart = slash + 1;
    }
    if (path.size() >= 12) {
        std::string suffix(path.substr(path.size() - 12));
        std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (suffix == ".render.json") return true;
    }
    const auto slash = path.find_last_of('/');
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash))
        return true; // Extensionless paths are valid Torque resource names.

    std::string extension(path.substr(dot));
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    std::string foldedPath(path);
    std::transform(foldedPath.begin(), foldedPath.end(), foldedPath.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });

    // MapGenius modern tree companions are stored beside their stock DTS
    // source. Keep GLB out of the general runtime allowlist so unrelated
    // converted models do not become implicit original assets.
    if (extension == ".glb") {
        return foldedPath.starts_with("shapes/@") &&
               foldedPath.find(".dts/") != std::string::npos;
    }

    // This is intentionally an allowlist. In particular, GLB and other
    // converted formats must never become an implicit runtime dependency.
    static constexpr std::string_view allowed[] = {
        ".dts", ".dsq", ".dif", ".ter", ".dml", ".ifl", ".bm8",
        ".gft", ".wav", ".ogg", ".mp3", ".mis", ".mispk", ".cs", ".gui", ".dso",
        ".vl2", ".vol", ".rec", ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tga", ".dds",
        // Generated texture companions retain the source path and append an
        // encoding suffix (for example `Oldwood.png.webp` / `.ktx2`).
        ".webp", ".ktx2",
        // Text data that stock and mod scripts read with FileObject
        // (autoload.cs reads prefs/autoload.ini).
        ".ini", ".txt",
        // Navigation and spawn graphs (terrains/<mission>.nav / .spn).
        ".nav", ".spn"
    };
    for (const auto candidate : allowed)
        if (extension == candidate) return true;
    // Tribes terrain materials use dotted logical names without a file
    // extension (for example `LushWorld.RockLight`). Texture resolution adds
    // the real raster/variant suffix after this policy check.
    if (foldedPath.starts_with("textures/terrain/")) return true;
    return false;
}

} // namespace TorchAssets
