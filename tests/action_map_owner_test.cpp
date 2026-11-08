#include "core/action_map_owner.h"

#include <cassert>

int main() {
    ActionMapKeys moveMap{"moveMap", 1, {10 /*g*/, 23 /*t*/, 4 /*a*/}, false};
    ActionMapKeys chatRoot{"chat", 2, {10 /*g*/}, true};

    // No maps: nothing owns the key.
    assert(actionMapKeyOwner({}, 10).empty());
    // Only moveMap pushed: it owns its keys, nothing owns others.
    assert(actionMapKeyOwner({moveMap}, 10) == "moveMap");
    assert(actionMapKeyOwner({moveMap}, 99).empty());
    // The voice menu pushed on top: its G binding wins over the moveMap's grenade.
    assert(actionMapKeyOwner({moveMap, chatRoot}, 10) == "chat");
    // T has no specific chat binding, so the menu's anykey takes it (cancel), not the zoom.
    assert(actionMapKeyOwner({moveMap, chatRoot}, 23) == "chat");
    // A key nobody binds still goes to the menu's anykey.
    assert(actionMapKeyOwner({moveMap, chatRoot}, 99) == "chat");

    // Without anykey the lower map keeps keys the menu does not bind.
    ActionMapKeys noAny{"chat", 2, {10}, false};
    assert(actionMapKeyOwner({moveMap, noAny}, 23) == "moveMap");
    assert(actionMapKeyOwner({moveMap, noAny}, 10) == "chat");

    // Menu popped (not in the list): moveMap owns G again.
    assert(actionMapKeyOwner({moveMap}, 10) == "moveMap");

    // Push order, not list order, decides: the later push wins.
    ActionMapKeys low{"low", 1, {5}, false}, high{"high", 3, {5}, false};
    assert(actionMapKeyOwner({high, low}, 5) == "high");
    assert(actionMapKeyOwner({low, high}, 5) == "high");
    return 0;
}
