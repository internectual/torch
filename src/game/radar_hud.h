#pragma once
class Game;
// The t2launch RadarHUD, drawn with PlayGui (at left, top, width, height in
// GUI coordinates), its disc ending above `bottom` (relative to PlayGui's
// top); only while $T2Launch::HudDemo::Radar is 1.
void renderRadarHud(Game& game, float left, float top, float width, float height, float bottom);
// The demo's horizontal compass ($T2Launch::HudDemo::CompassMode horizontal
// or both) as compass points on the horizon, with PlayGui.
bool horizonCompassEnabled();
void renderHorizonCompass(Game& game, float left, float top, float width, float height);
