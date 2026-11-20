#include "script/dso_reader.h"
#include "script/dso_opmap.h"

#include <cassert>
#include <cstdint>
#include <vector>

static void functionStorageStaysStable() {
    DSOFile file;
    file.functions.push_back(DSOFunction{"first"});
    DSOFunction* first = &file.functions.front();
    for (int i = 0; i < 256; ++i)
        file.functions.push_back(DSOFunction{"later" + std::to_string(i)});
    assert(first == &file.functions.front());
}

static void put32(std::vector<uint8_t>& data, uint32_t value) {
    data.push_back((uint8_t)value);
    data.push_back((uint8_t)(value >> 8));
    data.push_back((uint8_t)(value >> 16));
    data.push_back((uint8_t)(value >> 24));
}

static std::vector<uint8_t> minimalDso() {
    std::vector<uint8_t> data;
    put32(data, 1); // version
    put32(data, 0); // global strings
    put32(data, 0); // global floats
    put32(data, 0); // function strings
    put32(data, 0); // function floats
    put32(data, 0); // code slots
    put32(data, 0); // line breaks
    put32(data, 0); // identifiers
    return data;
}

static void opMapsDisambiguateVersion140() {
    // FUNC_DECL: canonical 0x00, demo 0x53. One declaration, no args, then RETURN.
    // slots: FUNC name ns pkg hasBody end argc | RETURN
    auto stream = [](uint32_t funcDecl) {
        return std::vector<uint32_t>{funcDecl, 1, 0, 0, 1, 8, 0, (uint32_t)DSOOpcode::OP_RETURN};
    };
    auto canon = stream(0x00), demo = stream(0x53);
    assert(dsoStreamDecodes(dsoOpMap(DSOOpMapId::Tribes2), canon));
    assert(!dsoStreamDecodes(dsoOpMap(DSOOpMapId::Tribes2Demo), canon));
    assert(dsoStreamDecodes(dsoOpMap(DSOOpMapId::Tribes2Demo), demo));
    assert(!dsoStreamDecodes(dsoOpMap(DSOOpMapId::Tribes2), demo));
    assert(dsoSelectOpMap(140, canon)->id == DSOOpMapId::Tribes2);
    assert(dsoSelectOpMap(140, demo)->id == DSOOpMapId::Tribes2Demo);
    assert(dsoSelectOpMap(174, demo) == nullptr);   // 174 is never the demo map
    assert(dsoSelectOpMap(9999, canon) == nullptr); // unknown version
    assert(dsoSelectOpMap(85, canon)->id == DSOOpMapId::Tribes2); // the demo's older shapes/*.cs.dso
    assert(dsoOpMap(DSOOpMapId::Tribes2Demo).canonical(0x53) == (uint32_t)DSOOpcode::OP_FUNC_DECL);
}

int main() {
    functionStorageStaysStable();
    opMapsDisambiguateVersion140();
    DSOReader reader;
    DSOFile file;
    auto valid = minimalDso();
    assert(reader.read(valid.data(), valid.size(), file));

    auto trailing = valid;
    trailing.push_back(0xff);
    assert(!reader.read(trailing.data(), trailing.size(), file));

    std::vector<uint8_t> truncatedFloats;
    put32(truncatedFloats, 1);
    put32(truncatedFloats, 0);
    put32(truncatedFloats, 1); // one global float, but no eight-byte payload
    assert(!reader.read(truncatedFloats.data(), truncatedFloats.size(), file));

    auto truncatedCode = minimalDso();
    truncatedCode.resize(24);
    truncatedCode[20] = 1; // one code slot, but no opcode
    assert(!reader.read(truncatedCode.data(), truncatedCode.size(), file));

    auto oversizedCode = minimalDso();
    oversizedCode[20] = 0;
    oversizedCode[21] = 0;
    oversizedCode[22] = 0;
    oversizedCode[23] = 4; // 64M code slots, with only the trailing header
    assert(!reader.read(oversizedCode.data(), oversizedCode.size(), file));

    auto truncatedIdentifiers = minimalDso();
    truncatedIdentifiers[28] = 1; // one identifier, but no pair
    truncatedIdentifiers.resize(32);
    assert(!reader.read(truncatedIdentifiers.data(), truncatedIdentifiers.size(), file));

    assert(!reader.read(nullptr, 0, file));
    return 0;
}
