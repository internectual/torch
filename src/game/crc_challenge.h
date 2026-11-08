#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

// The retail server's CRCChallengeEvent. Once a client holds the last datablock, the server sends a seed and the
// client answers with two totals over the shapes and textures its datablocks name; the server compares them with
// the ones it computed over its own files at startup (calling the datablocks-done step either way, but scheduling a
// disconnect when they differ). Without an answer a retail server never goes on to the mission, so a join stalls
// with every datablock delivered and nothing more sent.
//
// The routine mirrors the retail one (tribes2d 0x8105b94/0x8105fd0): the datablocks in id order; for each one that is
// a ShapeBaseData with a loaded shape, the CRC chain continues over "shapes/<shapeName>" and its size is added; with
// $Host::CRCTextures set, every material of the shape that is not a PlayerData's follows as textures/<name>.png and
// textures/<name>.bm8 when they exist. The chain is the table CRC-32 without the initial and final inversion, seeded
// with the challenge's seed and carried from file to file; the reply is the chain plus the sizes, and the sizes.
namespace CrcChallenge {

inline uint32_t update(uint32_t crc, const uint8_t* data, size_t size) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0xedb88320u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    for (size_t i = 0; i < size; ++i) crc = (crc >> 8) ^ table[(crc ^ data[i]) & 0xff];
    return crc;
}

// The classes derived from ShapeBaseData: the ones that name a shape the server counts.
inline bool isShapeBaseClass(const std::string& className) {
    return className == "ShapeBaseData" || className == "StaticShapeData" || className == "ItemData" ||
           className == "PlayerData" || className == "TurretData" || className == "MissionMarkerData" ||
           className == "FlyingVehicleData" || className == "HoverVehicleData" || className == "WheeledVehicleData" ||
           className == "CameraData";
}

// Players are checked on their shape alone.
inline bool checksTextures(const std::string& className) { return className != "PlayerData"; }

struct Datablock {
    std::string className;
    std::string shapeFile;
};

struct Files {
    // The bytes of a file by its logical path; false when there is none.
    std::function<bool(const std::string&, std::vector<uint8_t>&)> read;
    // The material names of a shape file (shapes/<name>), in the shape's order, an empty or "(null)" entry for a
    // material that carries no texture name (the animated ones).
    std::function<std::vector<std::string>(const std::string&, const std::vector<uint8_t>&)> materials;
};

struct Totals {
    uint32_t chain = 0;
    uint32_t sizes = 0;
    uint32_t crc() const { return chain + sizes; }
};

// `blocks` is in ascending datablock id order.
inline Totals compute(const std::vector<Datablock>& blocks, uint32_t seed, bool textures, const Files& files) {
    Totals totals;
    totals.chain = seed;
    // Each file is read once (a shape and its textures recur across datablocks) while the copies stay under a cap.
    using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
    std::map<std::string, Bytes> cache;
    size_t cached = 0;
    auto bytes = [&](const std::string& path) -> Bytes {
        auto it = cache.find(path);
        if (it != cache.end()) return it->second;
        auto data = std::make_shared<std::vector<uint8_t>>();
        Bytes found = files.read && files.read(path, *data) ? Bytes(data) : Bytes();
        if (!found || cached + data->size() <= (64u << 20)) {
            cache.emplace(path, found);
            if (found) cached += data->size();
        }
        return found;
    };
    auto fold = [&](const std::vector<uint8_t>& data) {
        totals.chain = update(totals.chain, data.data(), data.size());
        totals.sizes += (uint32_t)data.size();
    };
    for (const Datablock& block : blocks) {
        if (!isShapeBaseClass(block.className) || block.shapeFile.empty()) continue;
        const std::string shapePath = "shapes/" + block.shapeFile;
        const Bytes shape = bytes(shapePath);
        if (!shape) continue;
        fold(*shape);
        if (!textures || !checksTextures(block.className) || !files.materials) continue;
        for (const std::string& name : files.materials(shapePath, *shape)) {
            if (name.empty() || name == "(null)") continue;
            for (const char* extension : {".png", ".bm8"})
                if (const Bytes texture = bytes("textures/" + name + extension)) fold(*texture);
        }
    }
    return totals;
}

} // namespace CrcChallenge
