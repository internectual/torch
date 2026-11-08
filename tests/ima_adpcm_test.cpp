#include "audio/ima_adpcm.h"

#include <cassert>
#include <cstdint>
#include <vector>

int main() {
    // One mono block: predictor 1000, step index 0, then 8 nibbles of 0 (diff = step>>3 = 0).
    std::vector<uint8_t> block = {0xe8, 0x03, 0x00, 0x00, 0, 0, 0, 0};
    auto pcm = ImaAdpcm::decode(block.data(), block.size(), 1, 8);
    assert(pcm.size() == 9); // header sample + 8 decoded
    assert(pcm[0] == 1000);
    for (size_t i = 1; i < pcm.size(); ++i) assert(pcm[i] == 1000);

    // Nibble 0x7 at step index 0 (step 7): diff = 0 + 7/4 + 7/2 + 7 = 1+3+7 = 11; index += 8.
    std::vector<uint8_t> up = {0x00, 0x00, 0x00, 0x00, 0x77, 0, 0, 0};
    pcm = ImaAdpcm::decode(up.data(), up.size(), 1, 8);
    assert(pcm.size() == 9);
    assert(pcm[1] == 11);
    // Second sample: index 8 -> step 16: diff = 2 + 4 + 8 + 16 = 30 -> 41.
    assert(pcm[2] == 41);

    // Sign bit (0x8 | 0x7) subtracts and the predictor clamps at the int16 range.
    std::vector<uint8_t> clip = {0x00, 0x80, 0x58, 0x00, 0xff, 0xff, 0xff, 0xff};
    pcm = ImaAdpcm::decode(clip.data(), clip.size(), 1, 8);
    assert(pcm[0] == -32768);
    for (int16_t v : pcm) assert(v >= -32768);

    // Stereo: header for each channel, then 4 bytes per channel interleaved per 8 samples.
    std::vector<uint8_t> stereo = {0x0a, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
                                   0, 0, 0, 0, 0, 0, 0, 0};
    pcm = ImaAdpcm::decode(stereo.data(), stereo.size(), 2, 16);
    assert(pcm.size() == 2 + 16);
    assert(pcm[0] == 10 && pcm[1] == 20);
    assert(pcm[2] == 10 && pcm[3] == 20);

    // Garbage input decodes to nothing rather than crashing.
    assert(ImaAdpcm::decode(nullptr, 0, 1, 8).empty());
    assert(ImaAdpcm::decode(block.data(), block.size(), 3, 8).empty());
    return 0;
}
