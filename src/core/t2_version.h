#pragma once
// The Tribes 2 release Torch is targeting. Three version-like values depend on
// it and are NOT interchangeable (t2launch RESEARCH.md, "Master server list" and
// "Demo .rec version field"):
//   build        the build identifier getT2VersionNumber() returns (25034 =
//                0x61ca, 24834 = 0x6102): the HOST tab, a server's ping and
//                master info, and the browser's "Current Version" filter.
//   demoTag      the recording header's protocol tag (0x00330004 for 25034,
//                0x00300004 for 24834): a protocol tag, not the build number.
//   dsoMarker    the first word of a compiled script (.dso): 0xae for 25034,
//                0x8c for 24834.
// None is a constant: they come from the active target, which defaults to the
// current retail build, can be one of the presets below or a custom mix, and is
// set from torch.cfg / the environment / the dev panel. Code that checks or
// writes one of these reads it from here, so later work on older formats (old
// .dso/.rec files, netcode that follows the target) changes behaviour in one
// place. Selecting another target does not by itself make Torch parse that
// build's packet or bytecode formats.
#include <atomic>
#include <cstdint>
#include <string>

namespace T2Version {

struct Target {
    uint32_t build, demoTag, dsoMarker;
    const char* name;
    // Demo (isDemo) targets run from their own mod dir with a compiled-only init
    // script and report isDemo()==1. Empty strings mean "keep the defaults".
    bool isDemo = false;
    const char* modDir = "";
    const char* initScript = "";
};

inline constexpr Target kPresets[] = {
    {25034, 0x00330004, 0xae, "25034 (current retail)"},
    {24834, 0x00300004, 0x8c, "24834 (previous full patch)"},
    // Tribes 2 Demo (zz.ini CurrentVersion 0.24837.0.00). DSO version 140 like 24834 but
    // with OP_FUNC_DECL = 0x53 (script/dso_opmap). Demo recordings are not supported, so the
    // demo tag only fills the field and is never compared against a file.
    {24837, 0x00300004, 0x8c, "24837 (Tribes 2 demo)", true, "demo_base", "console_start_demo.cs"},
};

struct State {
    std::atomic<uint32_t> build{kPresets[0].build}, demoTag{kPresets[0].demoTag}, dsoMarker{kPresets[0].dsoMarker};
};
inline State& state() {
    static State s;
    return s;
}

inline uint32_t build() { return state().build.load(); }
inline uint32_t demoTag() { return state().demoTag.load(); }
inline uint32_t dsoMarker() { return state().dsoMarker.load(); }

inline void set(uint32_t build, uint32_t demoTag, uint32_t dsoMarker) {
    state().build = build;
    state().demoTag = demoTag;
    state().dsoMarker = dsoMarker;
}

// The preset whose build identifier is `build`, or nullptr for a custom one.
inline const Target* presetForBuild(uint32_t build) {
    for (const Target& t : kPresets)
        if (t.build == build) return &t;
    return nullptr;
}

// Targets a preset build (all three values), or only the build identifier for
// an unknown one (its tags stay as they are until set separately).
inline bool selectBuild(uint32_t build) {
    if (const Target* t = presetForBuild(build)) {
        set(t->build, t->demoTag, t->dsoMarker);
        return true;
    }
    state().build = build;
    return false;
}

// The two v140 dialects use different opcodes, so use the build, not the
// marker alone, to select the native compiler target.
inline const char* dsoCompilerTarget() {
    switch (build()) {
        case 25034: return "Tribes2";
        case 24834: return "Tribes2V24834";
        case 24837: return "Tribes2DemoV140";
        default: return nullptr;
    }
}

// Names a demo tag / DSO marker for messages ("24834", or "" when unknown).
inline const char* nameForDemoTag(uint32_t tag) {
    return tag == 0x00330004 ? "25034" : tag == 0x00300004 ? "24834" : "";
}
inline const char* nameForDsoMarker(uint32_t marker) {
    return marker == 0xae ? "25034" : marker == 0x8c ? "24834/demo" : "";
}

}  // namespace T2Version
