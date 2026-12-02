#pragma once

#include <cstdint>
#include <span>

// Historical Torch-only cache of function bodies. It contains neither
// top-level statements nor package metadata and is not native bytecode.
inline bool isLegacyTorchSourceCache(std::span<const uint8_t> bytes) {
    return bytes.size() >= 4 &&
        bytes[0] == 0x02 && bytes[1] == 0x4f && bytes[2] == 0x53 && bytes[3] == 0x54;
}
