// Usage: dso_opmap_probe <expected-map> <file.dso>
// Decodes a compiled script and checks which per-build opcode map the VM selects for it
// and that it holds exactly one function declaration.
#include "script/dso_opmap.h"
#include "script/dso_reader.h"

#include <cstdio>
#include <cstring>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: %s <map> <file.dso>\n", argv[0]); return 2; }
    DSOFile file;
    DSOReader reader;
    if (!reader.readFromFile(argv[2], file)) { std::fprintf(stderr, "%s: unreadable\n", argv[2]); return 1; }
    std::vector<uint32_t> slots;
    const uint8_t* p = file.code.data();
    size_t left = file.code.size();
    while (left && slots.size() < file.codeSize) {
        uint32_t op = *p++; --left;
        if (op == 0xFF && left >= 4) { std::memcpy(&op, p, 4); p += 4; left -= 4; }
        slots.push_back(op);
    }
    const DSOOpMap* map = dsoSelectOpMap(file.version, slots);
    if (!map) { std::fprintf(stderr, "%s: v%u decodes under no map\n", argv[2], file.version); return 1; }
    if (std::strcmp(map->name, argv[1]) != 0) {
        std::fprintf(stderr, "%s: v%u selected %s, expected %s\n", argv[2], file.version, map->name, argv[1]);
        return 1;
    }
    int functions = 0;
    for (size_t i = 0; i < slots.size();) {
        const uint32_t op = map->canonical(slots[i]);
        if (op == (uint32_t)DSOOpcode::OP_FUNC_DECL) ++functions;
        i += 1 + dsoOperandCount(op, slots, i);
    }
    if (functions != 1) { std::fprintf(stderr, "%s: %d functions, expected 1\n", argv[2], functions); return 1; }
    std::printf("%s: v%u -> %s ok\n", argv[2], file.version, map->name);
    return 0;
}
