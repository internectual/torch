#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ModernSurfaces {

// Each packed layer has a periodically padded 128x128 tile in a 256x256
// slot. The 64-pixel border isolates all generated mips through level six.
inline constexpr int Tile = 128, Slot = 256, Columns = 3, Layers = 6;
inline constexpr int Width = Columns * Slot, Height = 2 * Slot;
// MapGenius v1 `lush-surfaces.webp` is an 8x8 page sheet of 256px slices.
// The final two profile-selected pages are lush and desert detail relief.
inline constexpr int MapGeniusPage = 256, MapGeniusRows = 8;
inline constexpr int MapGeniusFirstDetailSlice = 52;
inline constexpr int MapGeniusDetailDepthSlice = 61;
inline constexpr int MapGeniusSheetSize = 2048;

inline std::string companionPath(const std::string& source, uint32_t crc) {
    char suffix[40];
    std::snprintf(suffix, sizeof(suffix), ".torch-%08x.surface.png", (unsigned)crc);
    return source + suffix;
}

inline size_t atlasPixel(int layer, int x, int y) {
    return ((size_t)(layer / Columns * Slot + y) * Width + layer % Columns * Slot + x) * 4;
}

inline int paddedSource(int cellCoordinate) { return (cellCoordinate + Tile / 2) % Tile; }

inline uint16_t encodeHeight(float height, float low, float span) {
    return (uint16_t)std::lround(std::clamp((height - low) / span, 0.0f, 1.0f) * 65535.0f);
}

}  // namespace ModernSurfaces
