#include "game/crc_challenge.h"

#include <cassert>
#include <cstdio>
#include <map>

using CrcChallenge::Datablock;
using CrcChallenge::Files;

namespace {

// The bit-at-a-time form of the same CRC-32 (reflected 0xedb88320, no inversion at either end).
uint32_t reference(uint32_t crc, const std::vector<uint8_t>& data) {
    for (uint8_t byte : data) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) crc = (crc & 1) ? (crc >> 1) ^ 0xedb88320u : crc >> 1;
    }
    return crc;
}

std::vector<uint8_t> bytes(const std::string& text) { return {text.begin(), text.end()}; }

struct Fixture {
    std::map<std::string, std::vector<uint8_t>> files;
    std::map<std::string, std::vector<std::string>> materials;
    int reads = 0;
    Files access() {
        Files f;
        f.read = [this](const std::string& path, std::vector<uint8_t>& data) {
            ++reads;
            auto it = files.find(path);
            if (it == files.end()) return false;
            data = it->second;
            return true;
        };
        f.materials = [this](const std::string& path, const std::vector<uint8_t>&) { return materials[path]; };
        return f;
    }
};

} // namespace

int main() {
    // The table CRC matches the bitwise one, and carries from one buffer to the next.
    {
        const auto first = bytes("The quick brown fox");
        const auto second = bytes(" jumps over the lazy dog");
        uint32_t chained = CrcChallenge::update(0x050f1856u, first.data(), first.size());
        chained = CrcChallenge::update(chained, second.data(), second.size());
        assert(chained == reference(reference(0x050f1856u, first), second));
        std::vector<uint8_t> whole = first;
        whole.insert(whole.end(), second.begin(), second.end());
        assert(chained == reference(0x050f1856u, whole));
        // With the usual inversions it is the standard CRC-32 ("123456789" -> cbf43926).
        const auto check = bytes("123456789");
        assert((~CrcChallenge::update(0xffffffffu, check.data(), check.size())) == 0xcbf43926u);
    }

    // Shapes of the ShapeBaseData classes are folded in id order; textures follow for all but players.
    {
        Fixture fixture;
        fixture.files["shapes/crate.dts"] = bytes("crate-shape");
        fixture.files["shapes/man.dts"] = bytes("man-shape");
        fixture.files["textures/skins/crate.png"] = bytes("crate-png");
        fixture.files["textures/skins/crate.bm8"] = bytes("crate-bm8");
        fixture.files["textures/skins/man.png"] = bytes("man-png");
        fixture.materials["shapes/crate.dts"] = {"skins/crate", "(null)", "", "skins/missing"};
        fixture.materials["shapes/man.dts"] = {"skins/man"};
        const std::vector<Datablock> blocks = {
            {"AudioProfile", "ignored.dts"},          // not a shape-bearing datablock
            {"StaticShapeData", "crate.dts"},
            {"PlayerData", "man.dts"},                // shape only: no textures for players
            {"ItemData", ""},                         // no shape named
            {"ItemData", "absent.dts"},               // the file is not there: not counted
            {"ShapeBaseImageData", "crate.dts"},      // not a ShapeBaseData
        };
        const auto totals = CrcChallenge::compute(blocks, 0x050f1856u, true, fixture.access());
        uint32_t expected = 0x050f1856u;
        uint32_t sizes = 0;
        for (const char* text : {"crate-shape", "crate-png", "crate-bm8", "man-shape"}) {
            expected = reference(expected, bytes(text));
            sizes += (uint32_t)std::string(text).size();
        }
        assert(totals.chain == expected);
        assert(totals.sizes == sizes);
        assert(totals.crc() == expected + sizes);

        // Without $Host::CRCTextures only the shapes count.
        Fixture plain = fixture;
        const auto shapesOnly = CrcChallenge::compute(blocks, 0x050f1856u, false, plain.access());
        uint32_t shapeChain = reference(reference(0x050f1856u, bytes("crate-shape")), bytes("man-shape"));
        assert(shapesOnly.chain == shapeChain);
        assert(shapesOnly.sizes == 11 + 9);
    }

    // A file that recurs is read once; a different seed gives a different chain over the same sizes.
    {
        Fixture fixture;
        fixture.files["shapes/octahedron.dts"] = bytes("octahedron");
        const std::vector<Datablock> blocks(4, Datablock{"MissionMarkerData", "octahedron.dts"});
        Files files = fixture.access();
        const auto a = CrcChallenge::compute(blocks, 1, false, files);
        assert(fixture.reads == 1);
        const auto b = CrcChallenge::compute(blocks, 2, false, files);
        assert(a.sizes == b.sizes && a.sizes == 40);
        assert(a.chain != b.chain);
    }

    std::puts("crc_challenge_test: ok");
    return 0;
}
