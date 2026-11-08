#pragma once
// Microsoft IMA ADPCM (WAVE format tag 0x0011) decoder. Tribes 2 ships its
// voice packs in this format: 4-bit samples in fixed-size blocks, each block
// opening with a 4-byte header per channel (int16 predictor, step index).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ImaAdpcm {

inline int16_t clampSample(int value) {
    return (int16_t)std::clamp(value, -32768, 32767);
}

// Decodes `size` bytes of block-aligned ADPCM data into interleaved 16-bit
// samples. A short final block decodes as far as its bytes go.
inline std::vector<int16_t> decode(const uint8_t* data, size_t size, int channels, int blockAlign) {
    static const int stepTable[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73,
        80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494,
        544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499,
        2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
        12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    static const int indexTable[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    std::vector<int16_t> out;
    if (!data || channels < 1 || channels > 2 || blockAlign < 4 * channels) return out;
    for (size_t blockStart = 0; blockStart + 4 * (size_t)channels <= size; blockStart += (size_t)blockAlign) {
        const size_t blockEnd = std::min(size, blockStart + (size_t)blockAlign);
        int predictor[2] = {0, 0}, index[2] = {0, 0};
        const size_t headerBytes = 4 * (size_t)channels;
        const size_t blockFirstSample = out.size();
        for (int ch = 0; ch < channels; ++ch) {
            const uint8_t* header = data + blockStart + 4 * (size_t)ch;
            predictor[ch] = (int16_t)(header[0] | (header[1] << 8));
            index[ch] = std::clamp((int)header[2], 0, 88);
        }
        // The header's predictor is the block's first sample, per channel.
        for (int ch = 0; ch < channels; ++ch) out.push_back((int16_t)predictor[ch]);
        // Then groups of 4 bytes (8 samples) per channel, channels interleaved.
        for (size_t group = blockStart + headerBytes; group + 4 * (size_t)channels <= blockEnd;
             group += 4 * (size_t)channels) {
            int16_t decoded[2][8];
            for (int ch = 0; ch < channels; ++ch) {
                for (int b = 0; b < 4; ++b) {
                    const uint8_t byte = data[group + 4 * (size_t)ch + (size_t)b];
                    for (int half = 0; half < 2; ++half) {
                        const int nibble = half ? (byte >> 4) : (byte & 0x0f);
                        const int step = stepTable[index[ch]];
                        int diff = step >> 3;
                        if (nibble & 1) diff += step >> 2;
                        if (nibble & 2) diff += step >> 1;
                        if (nibble & 4) diff += step;
                        if (nibble & 8) diff = -diff;
                        predictor[ch] = clampSample(predictor[ch] + diff);
                        index[ch] = std::clamp(index[ch] + indexTable[nibble & 7], 0, 88);
                        decoded[ch][b * 2 + half] = (int16_t)predictor[ch];
                    }
                }
            }
            for (int s = 0; s < 8; ++s)
                for (int ch = 0; ch < channels; ++ch) out.push_back(decoded[ch][s]);
        }
        (void)blockFirstSample;
    }
    return out;
}

} // namespace ImaAdpcm
