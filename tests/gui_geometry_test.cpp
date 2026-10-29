#include "core/gui_geometry.h"

#include <cassert>
#include <cmath>

int main() {
    const GuiViewport wide = guiViewport(1920, 1080, 640, 480);
    assert(wide.x == 240 && wide.y == 0 && wide.width == 1440 && wide.height == 1080);
    float x = 0, y = 0;
    assert(guiPhysicalToLogical(wide, 240, 0, x, y) && x == 0 && y == 0);
    assert(guiPhysicalToLogical(wide, 1680 - 1, 1079, x, y));
    assert(x > 639.0f && y > 479.0f - 1.0f);
    assert(!guiPhysicalToLogical(wide, 100, 100, x, y));
    float px = 0, py = 0;
    assert(guiLogicalToPhysical(wide, 320, 240, px, py));
    assert(px == 960.0f && py == 540.0f);
    assert(guiPhysicalToLogical(wide, px, py, x, y));
    assert(x == 320.0f && y == 240.0f);
    assert(!guiLogicalToPhysical(wide, -1, 0, px, py));

    const GuiViewport dpi = guiViewport(2560, 1440, 1280, 720);
    assert(std::abs(dpi.scale - 2.0f) < 0.001f);
    assert(guiPhysicalToLogical(dpi, 1280, 720, x, y));
    assert(std::abs(x - 640.0f) < 0.001f && std::abs(y - 360.0f) < 0.001f);

    const GuiViewport invalid = guiViewport(0, -1, 0, -1);
    assert(invalid.width == 1 && invalid.height == 1 && invalid.scale > 0.0f);
    assert(guiBitmapStartOffset(11,100)==61);
    assert(guiBitmapStartOffset(-300,100)==6);
    assert(guiBitmapStartOffset(300,0)==44);
    return 0;
}
