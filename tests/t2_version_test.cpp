// The targeted Tribes 2 release: presets, custom builds, and the naming helpers.
#include "core/t2_version.h"

#include <cassert>
#include <cstring>

int main() {
    using namespace T2Version;
    // The default is the current retail build.
    assert(build() == 25034 && demoTag() == 0x00330004 && dsoMarker() == 0xae);
    // A preset switches all three values (24834 is 0x6102, tag 0x00300004, DSO 0x8c).
    assert(selectBuild(24834));
    assert(build() == 24834 && demoTag() == 0x00300004 && dsoMarker() == 0x8c);
    // A custom build keeps the tags until they are set separately.
    assert(!selectBuild(30000));
    assert(build() == 30000 && demoTag() == 0x00300004 && dsoMarker() == 0x8c);
    set(30000, 0x00330004, 0xae);
    assert(demoTag() == 0x00330004 && dsoMarker() == 0xae);
    // The three values are distinct kinds of number.
    assert(presetForBuild(25034) && presetForBuild(25034)->demoTag != 25034);
    assert(!presetForBuild(1));
    assert(std::strcmp(nameForDemoTag(0x00300004), "24834") == 0 && !*nameForDemoTag(7));
    assert(std::strcmp(nameForDsoMarker(0xae), "25034") == 0 && !*nameForDsoMarker(7));
    selectBuild(25034);
    assert(build() == 25034);
    return 0;
}
