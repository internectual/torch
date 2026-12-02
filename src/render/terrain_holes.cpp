#include "render/renderer.h"

void TerrainBlock::setEmptySquareRuns(const std::vector<uint32_t>& runs) {
    emptySquares.assign((size_t)size * size, 0);
    // Runs are packed as x | (y << 8) | (count << 16).
    for (uint32_t packed : runs) {
        const uint32_t x = packed & 0xffu;
        const uint32_t y = (packed >> 8) & 0xffu;
        const uint32_t count = packed >> 16;
        if (y >= (uint32_t)size) continue;
        for (uint32_t i = 0; i < count; ++i)
            emptySquares[y * (uint32_t)size + ((x + i) % (uint32_t)size)] = 1;
    }
}

void TerrainBlock::coverMissionArea(float minX, float minZ, float maxX, float maxZ) {
    repeatBlocks = {};
    const double span = size * static_cast<double>(squareSize);
    if (!std::isfinite(span) || span <= 0 || !std::isfinite(minX) ||
        !std::isfinite(maxX) || !std::isfinite(minZ) || !std::isfinite(maxZ) ||
        !std::isfinite(worldOffset.x) || !std::isfinite(worldOffset.z) ||
        minX >= maxX || minZ >= maxZ) return;
    auto low = [](double offset) { return static_cast<int>(std::clamp(std::floor(offset), -2.0, 0.0)); };
    auto high = [](double offset) { return static_cast<int>(std::clamp(std::ceil(offset) - 1, 0.0, 2.0)); };
    const double z0 = worldOffset.z - span;
    repeatBlocks = {low((minX - worldOffset.x) / span), high((maxX - worldOffset.x) / span),
                    low((minZ - z0) / span), high((maxZ - z0) / span)};
}

bool TerrainBlock::isEmptySquare(float wx, float wz) const {
    if (emptySquares.empty() || size < 2 || squareSize <= 0.0f) return false;
    if (!contains(wx, wz)) return false;
    const int x = (int)std::floor((wx - worldOffset.x) / squareSize);
    const int z = (int)std::floor((worldOffset.z - wz) / squareSize);
    auto wrap = [this](int v) { return (v % size + size) % size; };
    return emptySquares[(size_t)wrap(z) * size + wrap(x)] != 0;
}
