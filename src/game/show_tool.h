#pragma once
// The TSShow shape viewer (tribes2 -show; game/showTSShape.cc): shapes
// loaded into a free or orbiting camera view drawn by ShowTSCtrl, with
// animation threads driven from the TSShow dialogs, and its console
// commands (showShapeLoad, showPlay, ...).
#include <string>

class Renderer;
class TorqueScript;

namespace ShowTool {

// Registers the show* console commands.
void registerNatives(TorqueScript& ts);
// ShowTSShape::advanceTime: threads, the dialogs' sliders and the camera,
// once per frame.
void advance(float dt);
// ShowTSCtrl: draws the loaded shapes from the show camera. The caller has
// set the viewport to the control; aspect is its width over height.
void render(Renderer& r, float aspect);
// A shape is loaded (the show set is not empty).
bool hasShapes();

} // namespace ShowTool
