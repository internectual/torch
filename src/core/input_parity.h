#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>

// Retail getBinding emits the device plus a tab plus the event name. The
// client maps only the primary mouse/joystick; accept both stock spellings.
constexpr char lowerInputAscii(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

constexpr bool equalInputName(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lowerInputAscii(a[i]) != lowerInputAscii(b[i])) return false;
    return true;
}

constexpr int actionMapDeviceIndex(std::string_view name) {
    if (name == "0" || equalInputName(name,"keyboard") || equalInputName(name,"keyboard0")) return 0;
    if (name == "1" || equalInputName(name,"mouse") || equalInputName(name,"mouse0")) return 1;
    if (name == "2" || equalInputName(name,"joystick") || equalInputName(name,"joystick0")) return 2;
    return -1;
}

constexpr const char* actionMapDeviceName(int index) {
    return index == 0 ? "keyboard" : index == 1 ? "mouse0" : index == 2 ? "joystick0" : "";
}

// As in retail ActionMap::processAction, relative mouse motion honors scale
// and inversion but ignores the joystick-style dead zone.
constexpr float applyMouseAxisBinding(float value, bool inverted, float scale) {
    return (inverted ? -value : value) * scale;
}

// SDL mouse button values are 1-based.  Keep these separate from array
// bounds so gameplay code does not accidentally treat slot zero as left click.
constexpr int mouseLeftButton = 1;
constexpr int mouseMiddleButton = 2;
constexpr int mouseRightButton = 3;

// SDL3 reports high-resolution wheel motion as fractional ticks. Torque's
// input map consumes the direction of a wheel event, so precise motion must
// not disappear during integer conversion.
constexpr int mouseWheelDirection(float delta) {
    return delta > 0.0f ? 1 : (delta < 0.0f ? -1 : 0);
}

// SDL may coalesce multiple notches before the frame is processed. Preserve
// the count for actions such as Tribes 2 weapon cycling.
constexpr int mouseWheelSteps(int delta) {
    // Avoid signed overflow for a malformed/extreme caller value.
    if (delta == std::numeric_limits<int>::min())
        return 0;
    return delta < 0 ? -delta : delta;
}

constexpr float wheelAxisValue(int delta, bool inverted = false) {
    const float value = static_cast<float>(delta);
    return inverted ? -value : value;
}

// SDL can report several whole notches in one event, or a fractional
// high-resolution notch. Preserve whole-notch magnitude and make fractional
// motion usable by emitting one directional step.
constexpr int mouseWheelDelta(float delta, bool flipped = false) {
    // SDL can deliver malformed or very large accumulated deltas.  Avoid the
    // undefined float-to-int conversion path while retaining a usable wheel
    // direction for weapon cycling.
    if (!std::isfinite(delta)) return 0;
    constexpr float minIntMagnitude = 2147483648.0f;
    if (delta > 0.0f) {
        const int whole = delta >= minIntMagnitude
            ? std::numeric_limits<int>::max() : static_cast<int>(delta);
        const int result = whole > 0 ? whole : 1;
        return flipped ? -result : result;
    }
    if (delta < 0.0f) {
        const float magnitude = -delta;
        const int whole = magnitude >= minIntMagnitude
            ? std::numeric_limits<int>::max() : static_cast<int>(magnitude);
        const int result = whole > 0 ? -whole : -1;
        return flipped ? -result : result;
    }
    return 0;
}

// Wheel input is a frame-local signed delta, not a persistent position.
constexpr int cycleIndexByWheel(int current, int wheelDelta, int count) {
    if (count <= 0) return current;
    const long long wrapped = static_cast<long long>(current) + wheelDelta;
    const long long remainder = wrapped % count;
    return static_cast<int>(remainder < 0 ? remainder + count : remainder);
}

// SDL scancodes for the top-row weapon slots 1..9,0.
constexpr int weaponSlotForScancode(int scancode) {
    if (scancode >= 30 && scancode <= 38) return scancode - 30;
    return scancode == 39 ? 9 : -1;
}

constexpr bool observerCyclePressed(bool reload, bool altFire) {
    return reload || altFire;
}

// Actions such as reload are edge-triggered in the native input map.
constexpr bool buttonPressed(bool down, bool wasDown) {
    return down && !wasDown;
}

constexpr uint8_t modifierShift = 1u << 0;
constexpr uint8_t modifierCtrl = 1u << 1;
constexpr uint8_t modifierAlt = 1u << 2;

constexpr uint8_t bindingModifierMask(std::string_view binding) {
    uint8_t mask = 0;
    std::size_t begin = 0;
    while (begin < binding.size()) {
        const std::size_t end = binding.find(' ', begin);
        const auto token = binding.substr(begin,
            end == std::string_view::npos ? binding.size() - begin : end - begin);
        if (token == "shift") mask |= modifierShift;
        else if (token == "ctrl" || token == "control") mask |= modifierCtrl;
        else if (token == "alt") mask |= modifierAlt;
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return mask;
}

// A binding fires only for its exact modifier chord. This prevents a plain
// key binding from also firing when a Ctrl/Shift/Alt variant is held.
constexpr bool modifiedBindingDown(bool keyDown, uint8_t requiredModifiers,
                                    uint8_t activeModifiers) {
    return keyDown && requiredModifiers == activeModifiers;
}

// Tribes 2's toggleZoom action latches on the press edge instead of treating
// the bound key or mouse button as a hold.
constexpr bool toggledActionState(bool down, bool wasDown, bool active) {
    return buttonPressed(down, wasDown) ? !active : active;
}

// Tribes 2 permits looking almost straight up or down. Keep this shared by
// local input and physics so camera aim does not change at the prediction
// boundary.
constexpr float cameraPitchLimit = 1.5f;

constexpr float clampCameraPitch(float pitch) {
    return pitch < -cameraPitchLimit ? -cameraPitchLimit :
        (pitch > cameraPitchLimit ? cameraPitchLimit : pitch);
}

// Free-camera yaw: mouse right turns toward screen right (fwd x up).
constexpr float freeCameraYaw(float yaw, float mouseDelta) {
    return yaw - mouseDelta;
}

// Free-camera directions. The camera lives in Y-up world space, except during
// demo playback where it is in Torque space (zUp). Torque space swaps the Y and
// Z axes, which mirrors the sense of yaw: turning right raises it there.
struct FreeCamBasis {
    float forward[3];
    float right[3];
    float up[3];
};

inline FreeCamBasis freeCameraBasis(float yaw, float pitch, bool zUp) {
    const float level = std::cos(pitch), rise = std::sin(pitch);
    const float s = std::sin(yaw), c = std::cos(yaw);
    if (zUp) return {{s * level, c * level, rise}, {c, -s, 0.0f}, {0.0f, 0.0f, 1.0f}};
    return {{s * level, rise, c * level}, {-c, 0.0f, s}, {0.0f, 1.0f, 0.0f}};
}

// Yaw and pitch that look along (x, y, z), the inverse of freeCameraBasis.
// Returns false for a zero-length direction.
inline bool freeCameraAngles(float x, float y, float z, bool zUp, float& yaw, float& pitch) {
    const float side = zUp ? y : z, rise = zUp ? z : y;
    const float length = std::sqrt(x * x + y * y + z * z);
    if (!(length > 0.0001f)) return false;
    yaw = std::atan2(x, side);
    const float ratio = rise / length;
    pitch = std::asin(ratio < -1.0f ? -1.0f : ratio > 1.0f ? 1.0f : ratio);
    return true;
}

// Free-camera input is a digital 3D direction. Normalize simultaneous
// forward/strafe/elevation inputs so diagonal movement keeps native speed.
constexpr float freeCameraMoveScale(bool forward, bool backward,
                                    bool left, bool right,
                                    bool up, bool down) {
    const int x = (right ? 1 : 0) - (left ? 1 : 0);
    const int y = (up ? 1 : 0) - (down ? 1 : 0);
    const int z = (forward ? 1 : 0) - (backward ? 1 : 0);
    const int lengthSquared = x * x + y * y + z * z;
    if (lengthSquared == 2) return 0.7071067812f;
    if (lengthSquared == 3) return 0.5773502692f;
    return 1.0f;
}
