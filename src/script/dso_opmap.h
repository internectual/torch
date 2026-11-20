#pragma once
// Per-build DSO opcode numbering. The file layout is identical across Tribes 2
// builds; only the byte -> opcode mapping differs (see ~/turd/src/opcodes.ts).
// DSOOpcode stays the canonical (TGE 1.0 / 25034) enum; a DSOOpMap translates a
// raw opcode slot of a given build to it. Operands are never translated, so
// translation must happen at dispatch, with operandCount() used to step over them.
#include "script/dso_reader.h"

#include <array>
#include <cstdint>
#include <vector>

enum class DSOOpMapId : uint8_t {
    Tribes2,     // 25034 / 24834 / TGE 1.0: canonical numbering (FUNC_DECL = 0x00)
    Tribes2Demo, // Tribes 2 demo: canonical numbering except FUNC_DECL = 0x53
};

constexpr uint32_t kDSOInvalidOp = 0xFFFFFFFFu;

struct DSOOpMap {
    DSOOpMapId id;
    const char* name;
    // raw slot value (< 256) -> canonical DSOOpcode value, or kDSOInvalidOp.
    std::array<uint32_t, 256> toCanonical;
    uint32_t canonical(uint32_t raw) const { return raw < 256 ? toCanonical[raw] : kDSOInvalidOp; }
};

const DSOOpMap& dsoOpMap(DSOOpMapId id);

// Maps that may apply to a file with this version word, most likely first.
// Version 140 (0x8c) is ambiguous between 24834 and the demo.
std::vector<DSOOpMapId> dsoOpMapCandidates(uint32_t version);

// Operand slots following a canonical opcode at slots[i] (FUNC_DECL reads argc).
// Returns kDSOInvalidOp when the operand count cannot be determined.
uint32_t dsoOperandCount(uint32_t canonicalOp, const std::vector<uint32_t>& slots, size_t i);

// True when a linear walk of `slots` under `map` consumes every opcode validly
// and ends exactly at slots.size().
bool dsoStreamDecodes(const DSOOpMap& map, const std::vector<uint32_t>& slots);

// Picks the first candidate map for `version` (hint tried first) under which the
// stream decodes; nullptr if none does.
const DSOOpMap* dsoSelectOpMap(uint32_t version, const std::vector<uint32_t>& slots,
                               const DSOOpMap* hint = nullptr);
