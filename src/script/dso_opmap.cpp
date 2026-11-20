#include "script/dso_opmap.h"

namespace {

DSOOpMap makeCanonical(DSOOpMapId id, const char* name) {
    DSOOpMap m{id, name, {}};
    m.toCanonical.fill(kDSOInvalidOp);
    // Canonical numbering is 0x00..0x52 (0xFE/0xFD/0xFF are synthetic, not raw slots).
    for (uint32_t i = 0; i <= (uint32_t)DSOOpcode::OP_BREAK; ++i) m.toCanonical[i] = i;
    return m;
}

DSOOpMap makeDemo() {
    DSOOpMap m = makeCanonical(DSOOpMapId::Tribes2Demo, "Tribes2Demo");
    // The demo relocates OP_FUNC_DECL from 0x00 to 0x53 (invalid sentinel 0x54).
    m.toCanonical[0x00] = kDSOInvalidOp;
    m.toCanonical[0x53] = (uint32_t)DSOOpcode::OP_FUNC_DECL;
    return m;
}

}  // namespace

const DSOOpMap& dsoOpMap(DSOOpMapId id) {
    static const DSOOpMap tribes2 = makeCanonical(DSOOpMapId::Tribes2, "Tribes2");
    static const DSOOpMap demo = makeDemo();
    return id == DSOOpMapId::Tribes2Demo ? demo : tribes2;
}

std::vector<DSOOpMapId> dsoOpMapCandidates(uint32_t version) {
    switch (version) {
        case 122: case 123:
            return {DSOOpMapId::Tribes2Demo};
        case 140:
            return {DSOOpMapId::Tribes2, DSOOpMapId::Tribes2Demo};
        case 33: case 174:
            return {DSOOpMapId::Tribes2};
        case 85:
            // An older compile of the same format (the demo's shapes/*.cs.dso); turd reads it
            // with the TGE 1.0 numbering, which is the standard map here.
            return {DSOOpMapId::Tribes2};
        default:
            return {};
    }
}

uint32_t dsoOperandCount(uint32_t op, const std::vector<uint32_t>& slots, size_t i) {
    switch ((DSOOpcode)op) {
        case DSOOpcode::OP_FUNC_DECL:
            // name, namespace, package, hasBody, endAddr, argc, args...
            return i + 6 < slots.size() ? 6 + slots[i + 6] : kDSOInvalidOp;
        case DSOOpcode::OP_CREATE_OBJECT:
            return 3;  // parent, isDataBlock, failJump
        case DSOOpcode::OP_ADD_OBJECT:
        case DSOOpcode::OP_END_OBJECT:
        case DSOOpcode::OP_JMP: case DSOOpcode::OP_JMPIF: case DSOOpcode::OP_JMPIFNOT:
        case DSOOpcode::OP_JMPIFF: case DSOOpcode::OP_JMPIFFNOT:
        case DSOOpcode::OP_JMPIF_NP: case DSOOpcode::OP_JMPIFNOT_NP:
        case DSOOpcode::OP_SETCURVAR: case DSOOpcode::OP_SETCURVAR_CREATE:
        case DSOOpcode::OP_SETCURFIELD:
        case DSOOpcode::OP_LOADIMMED_UINT: case DSOOpcode::OP_LOADIMMED_FLT:
        case DSOOpcode::OP_LOADIMMED_STR: case DSOOpcode::OP_LOADIMMED_IDENT:
        case DSOOpcode::OP_TAG_TO_STR:
        case DSOOpcode::OP_ADVANCE_STR_APPENDCHAR:
            return 1;
        case DSOOpcode::OP_CALLFUNC: case DSOOpcode::OP_CALLFUNC_RESOLVE:
            return 3;  // name, namespace, callType
        default:
            return 0;
    }
}

bool dsoStreamDecodes(const DSOOpMap& map, const std::vector<uint32_t>& slots) {
    size_t i = 0;
    while (i < slots.size()) {
        const uint32_t op = map.canonical(slots[i]);
        if (op == kDSOInvalidOp) return false;
        const uint32_t n = dsoOperandCount(op, slots, i);
        if (n == kDSOInvalidOp) return false;
        i += 1 + (size_t)n;
    }
    return i == slots.size();
}

const DSOOpMap* dsoSelectOpMap(uint32_t version, const std::vector<uint32_t>& slots, const DSOOpMap* hint) {
    std::vector<DSOOpMapId> cands = dsoOpMapCandidates(version);
    if (hint) {
        bool known = false;
        for (DSOOpMapId c : cands) known |= (c == hint->id);
        if (known) {
            std::vector<DSOOpMapId> ordered{hint->id};
            for (DSOOpMapId c : cands) if (c != hint->id) ordered.push_back(c);
            cands = std::move(ordered);
        }
    }
    for (DSOOpMapId c : cands)
        if (dsoStreamDecodes(dsoOpMap(c), slots)) return &dsoOpMap(c);
    return nullptr;
}
