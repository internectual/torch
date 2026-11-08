// The OS cursor must show over the dev panel even when the game draws its own.
#include "core/platform.h"
#include <cassert>

int main() {
    // Game view: hardware cursor only when the game wants one and draws none.
    assert(Platform::hardwareCursorVisible(true, false, false, false));
    assert(!Platform::hardwareCursorVisible(true, true, false, false));
    assert(!Platform::hardwareCursorVisible(false, false, false, false));
    // Dev panel open, pointer still over the game: unchanged.
    assert(!Platform::hardwareCursorVisible(true, true, true, false));
    // Over the panel strips: always visible, even with a software cursor
    // active or the game hiding the mouse.
    assert(Platform::hardwareCursorVisible(true, true, true, true));
    assert(Platform::hardwareCursorVisible(false, false, true, true));
    // Panel closed: "over panel" is meaningless.
    assert(!Platform::hardwareCursorVisible(true, true, false, true));
    return 0;
}
