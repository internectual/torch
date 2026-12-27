#include "core/gui_geometry.h"
#include "game/hud_parity.h"
#include "game/hud_nav_projection.h"

#include <cassert>
#include <cmath>

int main() {
    // Stock lobby at 640x480 and 800x600, 7px frame on each edge.
    const int history = 50 * 12 + 4;
    for (int pane : {164, 284}) {
        assert(guiLobbyChatY(pane, history, 0) + history == pane);
        assert(guiLobbyChatY(pane, history + 12, 0) + history + 12 == pane);
        assert(guiLobbyChatY(pane, history, 30) + history == pane + 30);
        assert(guiLobbyChatY(pane, history, 1000) == 0);
        assert(guiLobbyChatY(pane, 16, 0) == 0);
    }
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
    assert(HudParity::hideObserverHudBitmap(true, "clockHUD", "gui/hud_mistimer"));
    assert(HudParity::hideObserverHudBitmap(true, "sensorHudBack", "gui/hud_new_ping"));
    assert(HudParity::hideObserverHudBitmap(true, "sensorHud", "gui/hud_new_ping"));
    assert(!HudParity::hideObserverHudBitmap(true, "hudCompassBack", "gui/hud_new_compass"));
    assert(!HudParity::hideObserverHudBitmap(true, "clockHUD", "gui/custom_clock"));
    assert(!HudParity::hideObserverHudBitmap(false, "sensorHudBack", "gui/hud_new_ping"));
    // A marker behind and off to the right pins below centre in XY
    // mode even if its world height is far above the camera.
    const Point2F half{400, 300};
    const Point3F forward{0, 0.3f, -1};
    const Point2F ray = HudNavProjection::planarEdgeDirection({800, 99, 400}, forward, {4, -2});
    const Point2F belowRight = HudNavProjection::edgePoint(ray, half, 8);
    assert(std::abs(belowRight.x - 792) < 0.01f && std::abs(belowRight.y - 496) < 0.01f);
    const Point2F raised = HudNavProjection::planarEdgeDirection({800, -999, 400}, forward, {4, -2});
    assert(raised.x == ray.x && raised.y == ray.y);
    const Point2F normal = HudNavProjection::edgePoint({4, -2}, half, 8);
    assert(std::abs(normal.x - 792) < 0.01f && std::abs(normal.y - 104) < 0.01f);
    const Point2F vertical = HudNavProjection::planarEdgeDirection({1, 100, -1}, {0, 1, 0}, {4, -2});
    assert(vertical.x == 4 && vertical.y == -2);

    const float vp[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, -1, 0}};
    auto project = [&](Point3F world, bool allowRear, bool renderEdges, bool xy) {
        return HudNavProjection::projectMarker(vp, world, {0, 0, 0}, {0, 0, -1},
            {800, 600}, 8, allowRear, renderEdges, xy, true);
    };
    const auto onscreen = project({0.5f, 0.25f, -2}, true, false, false);
    const auto onscreenXY = project({0.5f, 0.25f, -2}, true, false, true);
    assert(onscreen && onscreenXY && !onscreen->edge);
    assert(onscreen->position.x == 500 && onscreen->position.y == 262.5f);
    assert(onscreenXY->position.x == onscreen->position.x && onscreenXY->position.y == onscreen->position.y);
    assert(!project({0.4f, 4, -2}, true, false, false)); // Elevated off-screen marker.
    assert(!project({0.2f, 0.1f, 2}, true, false, true)); // Rear marker when edge cues are disabled.
    assert(!project({0.2f, 0.1f, 2}, false, true, false)); // IFF still rejects rear targets.
    const auto rear = project({0.2f, 0.1f, 2}, true, true, false);
    const auto rearXY = project({0.2f, 0.1f, 2}, true, true, true);
    assert(rear && rear->edge && rear->position.x == 792 && rear->position.y < 300);
    assert(rearXY && rearXY->edge && rearXY->position.y == 592);
    // Stock's perspective edge placement clamps both screen coordinates,
    // while bearing projection intersects the edge along the bearing.
    const auto clampPerspective = [&](Point3F point, bool xy = false) {
        return HudNavProjection::projectMarker(vp, point, {0, 0, 0}, {0, 0, -1},
            {800, 600}, 8, true, true, xy, false);
    };
    const auto corner = clampPerspective({4, 8, -2});
    const auto right = clampPerspective({4, 0.5f, -2});
    const auto xyEdge = clampPerspective({4, 8, -2}, true);
    const auto clampedRear = clampPerspective({0, 0, 2});
    assert(corner && corner->edge && corner->position.x == 792 && corner->position.y == 8);
    assert(right && right->edge && right->position.x == 792 && right->position.y == 225);
    assert(xyEdge && xyEdge->edge && xyEdge->position.x == 792 && xyEdge->position.y == 104);
    assert(clampedRear && clampedRear->edge && clampedRear->position.y == 592);
    // Same high/low probe geometry as the 800x600 retail NavHUD capture:
    // elevation contributes to the angular bearing, not to the side sign.
    const auto stockXY = [&](Point3F point) {
        return HudNavProjection::projectMarker(vp, point, {0, 0, 0}, {0, 0, -1},
            {800, 600}, 8, true, true, true, false, true);
    };
    const auto elevated = stockXY({27, 200, -50});
    const auto below = stockXY({-49, -200, -50});
    assert(elevated && elevated->edge && elevated->position.x == 792 &&
           std::abs(elevated->position.y - 203) < 0.25f);
    assert(below && below->edge && below->position.x == 8 &&
           std::abs(below->position.y - 205) < 0.25f);
    const auto stockInterior = stockXY({0.5f, 0.25f, -2});
    assert(stockInterior && !stockInterior->edge &&
           stockInterior->position.x == 500 && stockInterior->position.y == 262.5f);
    // 90-degree horizontal FOV at 800x600. A shallow rear anchor
    // belongs near the reticle height, not at a corner due to tiny depth.
    const float wideView[4][4] = {{1,0,0,0},{0,4.0f/3.0f,0,0},{0,0,1,0},{0,0,-1,0}};
    auto stockPerspective = [&](Point3F point) {
        return HudNavProjection::projectMarker(wideView, point, {0, 0, 0}, {0, 0, -1},
            {800, 600}, 8, true, true, false, false, true);
    };
    const auto shallowRear = stockPerspective({100, 10, 25});
    const auto oppositeRear = stockPerspective({-200, -25, 30});
    const auto frontSide = stockPerspective({200, 25, -100});
    assert(shallowRear && shallowRear->position.x == 792 && std::abs(shallowRear->position.y - 245) < 2);
    assert(oppositeRear && oppositeRear->position.x == 8 && std::abs(oppositeRear->position.y - 369) < 2);
    assert(frontSide && frontSide->position.x == 792 && std::abs(frontSide->position.y - 237) < 2);
    const auto centreRear = project({0, 0, 2}, true, true, false);
    assert(centreRear && centreRear->edge && centreRear->position.x == 400 && centreRear->position.y == 592);
    return 0;
}
