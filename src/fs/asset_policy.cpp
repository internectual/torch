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
    if (path.size() >= 13) {
        std::string suffix(path.substr(path.size() - 13));
        std::transform(suffix.begin(), suffix.end(), suffix.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        if (suffix == ".lighting.bin") return true;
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

    // Authored MapGenius growth recipes belong to their matching DTS
    // companion directory, just like the generated tree model.
    if (foldedPath.ends_with(".tree.json")) {
        std::string_view companion = foldedPath;
        if (companion.starts_with("shapes/")) companion.remove_prefix(7);
        if (!companion.starts_with("@")) return false;
        const size_t sourceEnd = companion.find(".dts/");
        if (sourceEnd == std::string_view::npos || sourceEnd <= 1) return false;
        const auto sourceName = companion.substr(1, sourceEnd - 1);
        const auto recipe = companion.substr(sourceEnd + 5);
        return recipe.size() == sourceName.size() + 10 &&
               recipe.substr(0, sourceName.size()) == sourceName &&
               recipe.substr(sourceName.size()) == ".tree.json";
    }

    // MapGenius modern tree companions are stored beside their stock DTS
    // source. Keep GLB out of the general runtime allowlist so unrelated
    // converted models do not become implicit original assets.
    if (extension == ".glb") {
        std::string_view companion = foldedPath;
        if (companion.starts_with("shapes/")) companion.remove_prefix(7);
        if (!companion.starts_with("@")) return false;
        const size_t sourceEnd = companion.find(".dts/");
        if (sourceEnd == std::string_view::npos || sourceEnd <= 1) return false;
        const std::string_view sourceName = companion.substr(1, sourceEnd - 1);
        const std::string_view companionName = companion.substr(sourceEnd + 5);
        return companionName.size() == sourceName.size() + 4 &&
               companionName.substr(0, sourceName.size()) == sourceName &&
               companionName.substr(sourceName.size()) == ".glb";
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
    // Player skin materials are also addressed by dotted logical names
    // (for example `textures/skins/horde.lbioderm`). Let the texture resolver
    // append the actual image extension while limiting this exception to the
    // stock armor material names.
    if (foldedPath.starts_with("textures/skins/")) {
        static constexpr std::string_view skinMaterials[] = {
            ".lmale", ".mmale", ".hmale", ".lfemale", ".mfemale", ".hfemale",
            ".lbioderm", ".mbioderm", ".hbioderm"
        };
        for (const auto material : skinMaterials)
            if (foldedPath.ends_with(material)) return true;
    }
    return false;
}

} // namespace TorchAssets
