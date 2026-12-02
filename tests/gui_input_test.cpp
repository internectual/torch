#include "core/gui_input.h"
#include "game/observer_parity.h"
#include "core/input_parity.h"
#include "core/joystick_input.h"
#include <limits>
#include "render/gui_renderer.h"

#include <cassert>
#include <cmath>

int main() {
    assert(GuiBitmapStatePolicy::horizontalStateCount(105, 33) == 3);
    assert(GuiBitmapStatePolicy::horizontalStateCount(104, 24) == 4);
    const auto closeHoverSlice = GuiBitmapStatePolicy::horizontalSlice(105, 3, 1);
    assert(std::abs(closeHoverSlice.x - 36.0f) < 0.001f);
    assert(std::abs(closeHoverSlice.width - 33.0f) < 0.001f);
    assert(GuiBitmapStatePolicy::commanderToolFrame(false, false) == 0);
    assert(GuiBitmapStatePolicy::commanderToolFrame(true, true) == 1);
    assert(GuiBitmapStatePolicy::commanderToolFrame(false, true) == 2);
    assert(GuiBitmapStatePolicy::commanderToolFrame(true, false) == 3);
    const auto commanderOn = GuiBitmapStatePolicy::horizontalSlice(184, 4, 3);
    assert(commanderOn.x == 139 && commanderOn.width == 44);

    const auto v = ObserverParity::turretDirection(2,0,1.570796327f);
    assert(std::abs(v[0]) < .00001f && v[1] > .99f && std::abs(v[2]) < .00001f);
    const auto reversed = ObserverParity::turretDirection(3,1.570796327f,1.570796327f);
    assert(reversed[0] < -.99f && std::abs(reversed[1]) < .00001f);
    const auto rightClick = guiContextPopupRect(620,460,120,20,4,640,480);
    assert(rightClick.x == 520 && rightClick.y == 400);
    assert(rightClick.rowAt(620,401) == 0 && rightClick.rowAt(620,463) == 3);
    assert(rightClick.rowAt(640,463) == -1 && rightClick.rowAt(620,480) == -1);
    assert(nextGuiFocus(0, 3, false) == 1);
    assert(nextGuiFocus(0, 3, true) == 2);
    assert(nextGuiFocus(2, 3, false) == 0);
    assert(nextGuiFocus(3, 3, false) == 0);

    assert(std::abs(guiSliderValueAt(-10, 10, 100, 0, 10, 0) - 0) < 0.001f);
    assert(std::abs(guiSliderValueAt(60, 10, 100, 0, 10, 5) - 6) < 0.001f);
    assert(std::abs(guiSliderValueAt(60, 10, 100, 10, 20, 2) - 15) < 0.001f);
    assert(std::abs(guiSliderValueAt(200, 10, 100, 0, 10, 0) - 10) < 0.001f);

    assert(guiScrollAfterWheel(0, 500, 100, -1) == 30);
    assert(guiScrollAfterWheel(490, 500, 100, 1) == 400);
    assert(guiScrollAfterWheel(0, 50, 100, -1) == 0);
    assert(guiScrollAfterWheel(120, 500, 100, 0) == 120);
    // Scrollbar page-track clicks use the side of the thumb: right/up
    // advances toward later content, while left/down moves toward the start.
    assert(guiScrollAfterPage(100, 500, 100, 1) == 180);
    assert(guiScrollAfterPage(100, 500, 100, -1) == 20);
    assert(guiScrollAfterPage(450, 500, 100, 1) == 400);
    assert(mouseWheelDirection(0.25f) == 1);
    assert(mouseWheelDirection(-0.25f) == -1);
    assert(mouseWheelDirection(0.0f) == 0);
    assert(mouseWheelDelta(3.0f) == 3);
    assert(mouseWheelDelta(-2.0f) == -2);
    assert(mouseWheelDelta(0.25f) == 1);
    assert(mouseWheelDelta(std::numeric_limits<float>::infinity()) == 0);
    assert(mouseWheelDelta(2147483648.0f) == std::numeric_limits<int>::max());
    assert(mouseWheelDelta(-2147483648.0f, true) == std::numeric_limits<int>::max());
    assert(mouseWheelDelta(-0.25f) == -1);
    assert(mouseWheelDelta(0.0f) == 0);
    assert(mouseWheelSteps(3) == 3);
    assert(mouseWheelSteps(-2) == 2);
    assert(mouseWheelSteps(0) == 0);
    assert(wheelAxisValue(1) == 1.0f);
    assert(wheelAxisValue(-2) == -2.0f);
    assert(wheelAxisValue(1, true) == -1.0f);
    assert(actionMapDeviceIndex("mouse") == 1);
    assert(actionMapDeviceIndex("MOUSE0") == 1);
    assert(actionMapDeviceIndex("joystick") == 2);
    assert(actionMapDeviceIndex("joystick0") == 2);
    assert(actionMapDeviceIndex("keyboard") == 0);
    assert(actionMapDeviceIndex("joystick1") == -1);
    assert(std::string_view(actionMapDeviceName(1)) == "mouse0");
    assert(std::string_view(actionMapDeviceName(2)) == "joystick0");
    assert(applyMouseAxisBinding(4.0f, true, 1.5f) == -6.0f);
    assert(applyMouseAxisBinding(-3.0f, false, .5f) == -1.5f);
    assert(cycleIndexByWheel(4, 1, 63) == 5);
    assert(cycleIndexByWheel(0, -1, 63) == 62);
    assert(cycleIndexByWheel(62, 2, 63) == 1);
    assert(toggledActionState(true, false, false));
    assert(toggledActionState(false, true, true));
    assert(toggledActionState(false, false, true));
    assert(toggledActionState(true, true, true));
    assert(modifiedBindingDown(true, modifierShift, modifierShift));
    // Releasing Shift while the primary key remains held must emit cmdOff.
    assert(!modifiedBindingDown(true, modifierShift, 0));
    assert(modifiedBindingDown(true, 0, 0));
    assert(!modifiedBindingDown(true, 0, modifierShift));
    assert(modifiedBindingDown(true, modifierCtrl, modifierCtrl));
    assert(!modifiedBindingDown(true, 0, modifierCtrl));
    assert(bindingModifierMask("ctrl w") == modifierCtrl);
    assert(bindingModifierMask("shift numpad1") == modifierShift);
    assert(bindingModifierMask("ctrl shift k") == (modifierCtrl | modifierShift));

    assert(JoystickInput::axisIndex("xaxis") == 0);
    assert(JoystickInput::axisIndex("RYAXIS") == 4);
    assert(JoystickInput::axisIndex("slider1") == 7);
    assert(JoystickInput::axisIndex("button0") == -1);
    assert(JoystickInput::buttonIndex("button0") == 0);
    assert(JoystickInput::buttonIndex("BUTTON12") == 12);
    assert(JoystickInput::buttonIndex("buttonx") == -1);
    assert(std::abs(JoystickInput::normalizeAxis(-32768) + 1.0f) < 1e-6f);
    assert(std::abs(JoystickInput::normalizeAxis(32767) - 1.0f) < 1e-6f);
    assert(JoystickInput::applyAxisBinding(0.05f, false, true, -0.1f, 0.1f,
                                           false, 1.0f) == 0.0f);
    assert(std::abs(JoystickInput::applyAxisBinding(0.5f, true, true, -0.1f, 0.1f,
                                                    true, 0.5f) + 0.25f) < 1e-6f);
    assert(JoystickInput::povPressed(0x03, "upov"));
    assert(JoystickInput::povPressed(0x03, "uprightov"));
    assert(!JoystickInput::povPressed(0x01, "rpov"));

    GuiMouseCapture capture;
    capture.begin(1);
    assert(capture.active && capture.button == 1);
    capture.release();
    assert(!capture.active && capture.button == 0);

    GuiControl root, child, sibling;
    child.parent = &root;
    assert(root.owns(&root));
    assert(root.owns(&child));
    assert(!root.owns(&sibling));
    assert(!root.owns(nullptr));
    return 0;
}
