#pragma once
// The native form of Shazbot Vision, drawn into the window's game canvas as a
// GUI-layer control in place of the first-person scene: the top-down Command
// Circuit (north-up, 100 m grid, area frame, terrain and interiors drawn by
// torch's own renderer, units by team with heading/health/flag, range rings and
// click-select) with an orbit camera option and a scoreboard / events / chat
// overlay. It reads the same Frame the browser page is sent, so both stay
// consistent. With view=web the canvas shows a card with the page's address
// and an Open button instead. View only: it never sends orders.
#include <string>

class Game;
class Platform;
class Renderer;

namespace Vision {

class Canvas {
public:
    static Canvas& instance();

    // True while the view owns the game canvas (the pointer is freed for it).
    bool wantsPointer(const Game& game) const;
    // Draw into the canvas rectangle and handle its input. Call once per frame
    // after the game's own frame, before the buffer swap.
    void draw(Renderer& r, Platform& plat, Game& game);

    // The projection the last draw used, for tests and picking.
    bool project(const double world[3], float& x, float& y) const;
    const std::string& selected() const { return selection; }

private:
    Canvas() = default;
    struct View;
    bool orbit = false;
    bool follow = false;
    bool showTerrain = true;
    bool showGrid = true;
    bool showSidebar = true;
    double centerX = 0, centerY = 0;   // Torque world, what the view is centred on
    double metersPerPixel = 4.0;       // top-down scale
    double orbitYaw = 0.6, orbitPitch = 0.75, orbitDist = 700;
    std::string fittedFor;             // map the framing was last fitted to
    bool fittedWithArea = false;       // ... and whether the mission area was known then
    std::string selection;             // player name
    bool prevLeft = false, dragging = false, dragMoved = false;
    float pressX = 0, pressY = 0, lastX = 0, lastY = 0;
    bool prevOpen = false;
    float proj[16]{}, view[16]{}, viewProj[16]{};
    float screenW = 0, screenH = 0;
    bool haveProjection = false;
};

} // namespace Vision
