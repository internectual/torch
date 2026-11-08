#pragma once
// ActionMap stack key ownership. Torque offers a key event to the pushed maps
// from the top of the stack down; the first map with a binding for that key
// takes it, and a map holding an "anykey" binding takes every key it has no
// specific binding for. The voice menu relies on this: its pushed menu map
// must keep G/T/A from also reaching the moveMap's grenade / zoom bindings,
// and its anykey cancel must see every other key.
#include <set>
#include <string>
#include <vector>

struct ActionMapKeys {
    std::string name;
    int pushSeq = 0;           // higher = pushed later = nearer the top
    std::set<int> scancodes;   // specific keyboard bindings
    bool anyKey = false;       // has an "anykey" binding
};

// The map that takes `scancode`, or "" when no pushed map claims it. The
// GlobalActionMap is not in the stack: it sees events first regardless.
inline std::string actionMapKeyOwner(const std::vector<ActionMapKeys>& pushedMaps, int scancode) {
    const ActionMapKeys* specific = nullptr;
    const ActionMapKeys* any = nullptr;
    for (const auto& map : pushedMaps) {
        if (map.scancodes.count(scancode)) {
            if (!specific || map.pushSeq > specific->pushSeq) specific = &map;
        } else if (map.anyKey) {
            if (!any || map.pushSeq > any->pushSeq) any = &map;
        }
    }
    // A map nearer the top with anykey still outranks a lower map's specific binding.
    if (specific && any && any->pushSeq > specific->pushSeq) return any->name;
    if (specific) return specific->name;
    return any ? any->name : std::string();
}
