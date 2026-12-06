#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include "core/joystick_input.h"

// SDL3 scancode constants (USB HID usage table)
constexpr int SCANCODE_GRAVE   = 53;  // ~ key
constexpr int SCANCODE_M       = 16;  // M key (SDL3: 16, was 50 in SDL2)
constexpr int SCANCODE_PAUSE   = 72;  // Pause/Break (SDL3: 72, was 110 in SDL2)
constexpr int SCANCODE_RETURN  = 40;
constexpr int SCANCODE_ESCAPE  = 41;
constexpr int SCANCODE_F12     = 69;  // F12 key (SDL3)
constexpr int SCANCODE_BACKSPACE = 42;
constexpr int SCANCODE_SPACE   = 44;
constexpr int SCANCODE_TAB     = 43;
constexpr int SCANCODE_UP      = 82;
constexpr int SCANCODE_DOWN    = 81;
constexpr int SCANCODE_F1      = 58;
constexpr int SCANCODE_R       = 21;
constexpr int SCANCODE_W       = 26;
constexpr int SCANCODE_A       = 4;
constexpr int SCANCODE_S       = 22;
constexpr int SCANCODE_D       = 7;
constexpr int SCANCODE_P       = 19;
constexpr int SCANCODE_E       = 8;
constexpr int SCANCODE_Q       = 20;
constexpr int SCANCODE_F2      = 59;
constexpr int SCANCODE_F3      = 60;
constexpr int SCANCODE_F4      = 61;
constexpr int SCANCODE_LBRACKET = 47;
constexpr int SCANCODE_RBRACKET = 48;
constexpr int SCANCODE_PERIOD  = 54;
constexpr int SCANCODE_PAGEUP  = 75;
constexpr int SCANCODE_PAGEDOWN = 78;
constexpr int SCANCODE_HOME    = 74;
constexpr int SCANCODE_END     = 77;
constexpr int SCANCODE_LEFT    = 80;
constexpr int SCANCODE_RIGHT   = 79;
constexpr int SCANCODE_DELETE  = 76;
constexpr int SCANCODE_LCTRL  = 224;
constexpr int SCANCODE_RCTRL  = 228;
constexpr int SCANCODE_LSHIFT = 225;
constexpr int SCANCODE_LALT   = 226;
constexpr int SCANCODE_LGUI   = 227;
constexpr int SCANCODE_RSHIFT = 229;
constexpr int SCANCODE_RALT   = 230;
constexpr int SCANCODE_RGUI   = 231;
struct PlatformConfig {
    std::string title = "Tribes 2";
    int32_t width = 1024;
    int32_t height = 768;
    bool fullscreen = false;
    bool vsync = true;
    int32_t msaaSamples = 0;
};

struct InputState {
    bool keysDown[512]{};
    // Scancodes consumed for this key press (e.g. a GuiInputCtrl capture
    // swallowed the key). Held until the physical key is released so global
    // handlers (console ~ toggle, etc.) don't re-trigger on a re-delivered
    // keydown event after the capture dialog has already been popped.
    bool consumedSc[512]{};
    bool mouseButtons[8]{};
    // The real button state, never cleared by the dev panel (which clears
    // mouseButtons so the game doesn't see clicks meant for it).
    bool physicalMouseButtons[8]{};
    bool consumedMouse[8]{};
    bool joystickButtons[JoystickInput::MaxButtons]{};
    bool consumedJoystickButtons[JoystickInput::MaxButtons]{};
    std::vector<int> joystickButtonPressQueue;
    float joystickAxes[JoystickInput::MaxAxes]{};
    bool consumedJoystickAxes[JoystickInput::MaxAxes]{};
    uint8_t joystickHat = 0;
    bool consumedJoystickHat = false;
    bool joystickConnected = false;
    int32_t mouseX{}, mouseY{}, mouseDeltaX{}, mouseDeltaY{};
    int32_t mouseWheel{};
    std::string textInput; // consumed text this frame (SDL_TEXT_INPUT)
    std::vector<int> keyPressQueue; // edge-triggered keydowns this frame (scancodes)
    std::vector<int> keyRepeatQueue; // OS auto-repeat keydowns this frame (scancodes)
    bool focusLost = false;
};

class Platform {
public:
    Platform();
    ~Platform();

    bool init(const PlatformConfig& config);
    void shutdown();
    bool processEvents();
    void swapBuffers();
    // GuiCanvas::setRenderFront: frames draw to the front buffer and are not
    // swapped.
    void setRenderFront(bool front);
    bool renderFrontEnabled() const { return renderFront; }
    // The OpenGL context version actually created (4.5, 4.3 or 3.3).
    int glMajor = 0, glMinor = 0;
    bool glAtLeast(int major, int minor) const { return glMajor > major || (glMajor == major && glMinor >= minor); }
    // videoSetGammaCorrection: brightness of the finished frame, applied just
    // before the swap. 1 leaves the image untouched.
    void setGamma(float g) { gamma = g; }
    // Distinct width x height modes the primary display offers, ascending.
    std::vector<std::pair<int, int>> displayModes() const;
    // The desktop's current mode (what a windowed mode must stay under).
    std::pair<int, int> desktopSize() const;
    // Alt+Enter: called instead of delivering the key.
    std::function<void()> onToggleFullscreen;
    // Print Screen: handled with the raw SDL event, so it works in every mode,
    // with any GUI up, and with the developer panel open.
    std::function<void()> onPrintScreen;
    // Developer panel. While enabled the frame is drawn into an offscreen
    // target covering the window's upper-left; swapBuffers() copies it there
    // and then calls onDevPanelDraw (window-space, origin top-left) to draw
    // the panel around it.
    void setDevPanelEnabled(bool on);
    bool devPanelEnabled() const { return devPanelOn; }
    void setClipboardText(const std::string& text);
    // The pointer is over the panel rather than the game: the software cursor
    // is only drawn inside the game view, so the real one has to show there.
    void setDevPanelPointerOver(bool over);
    // Whether the OS cursor should be shown: the game wants a pointer and
    // draws none of its own, or the pointer is out over the dev panel.
    static bool hardwareCursorVisible(bool mouseWanted, bool softwareCursor, bool devPanelOn,
                                      bool overPanel) {
        if (devPanelOn && overPanel) return true;
        return mouseWanted && !softwareCursor;
    }
    // Panel strip sizes in window units (0 while the panel is hidden).
    int32_t devPanelRightWidth() const;
    int32_t devPanelBottomHeight() const;
    // (window units, window pixels)
    std::function<void(int32_t winW, int32_t winH, int32_t pxW, int32_t pxH)> onDevPanelDraw;
    // Called once the panel is drawn (the window now holds the finished frame).
    std::function<void()> onFrameComposed;
    // While the panel is up, Alt frees a captured (game-look) pointer so the
    // panel can be used.
    void setDevPanelPointerFree(bool free);
    float gammaValue() const { return gamma; }
    bool isRunning() const;
    bool hasJoystick() const;

    InputState& input() { return inputState; }
    InputState& localUiInput() { return localCanvas ? localInputState : inputState; }
    void setLocalCanvas(bool enabled);
    // Local presentation runs after the game image is submitted to the web player.
    std::function<void()> onLocalCanvasDraw;
    // Merge browser events only after the native developer panel has read local input.
    void drainRemoteInput(bool allow = true);
    bool remoteKeyDown(int code) const {
        return code > 0 && code < 512 && remoteKeys[code] && !localGameKeys[code];
    }
    void releaseRemoteInput();

    // Input from the Vision player page (a remote browser), delivered into the
    // gameplay InputState at the next drainRemoteInput(). Thread-safe.
    struct RemoteInput {
        enum Kind { Key, Button, Motion, Wheel, Text, Release } kind = Key;
        int code = 0;            // Key: SDL scancode; Button: 1 left 2 middle 3 right
        bool down = false;       // Key/Button
        bool hasPosition = false;
        double fx = 0, fy = 0;   // Motion: pointer position as a fraction of the canvas
        double dx = 0, dy = 0;   // Motion: relative movement (window units); Wheel: dy
        std::string text;        // Text
    };
    void injectRemoteInput(const RemoteInput& in);
    // The game wants the pointer captured (mouse-look); a remote page mirrors that.
    bool relativeMouseWanted() const { return relativeWanted; }
    bool mouseVisibleWanted() const { return mouseWanted; }

    // The size the game renders at: the whole window, or the upper-left
    // region left over while the developer panel is shown.
    int32_t width() const;
    int32_t height() const;
    int32_t windowWidth() const;
    int32_t windowHeight() const;
    int32_t drawableWidth() const;
    int32_t drawableHeight() const;
    float aspect() const;
    double time() const;
    uint64_t frameCount() const;

    void setTitle(const char* title);
    bool setVideoMode(int32_t width, int32_t height, bool fullscreen, bool vsync);
    // The swap interval alone (no mode change): 1 waits for vertical blank, 0 presents at once.
    void setVSync(bool vsync);
    void showMouse(bool show);
    // While the GUI draws its software cursor the OS cursor stays hidden;
    // showMouse records what is wanted otherwise.
    void setSoftwareCursor(bool on);
    bool enableMouse();
    bool disableMouse();
    void setMousePos(int32_t x, int32_t y);
    void setRelativeMouse(bool relative);
    bool isRelativeMouse() const;

    void startTextInput();
    void stopTextInput();

    void* nativeWindow();
    void* nativeGLContext();

    using ResizeCallback = std::function<void(int32_t w, int32_t h)>;
    void setResizeCallback(ResizeCallback cb);

private:
    struct Impl;
    Impl* impl;
    InputState inputState, localInputState;
    bool localCanvas = false;
    bool remoteInputMerged = false;
    bool localGameKeys[512]{}, localGameButtons[8]{};
    bool remoteKeys[512]{}, remoteButtons[8]{};
    bool running = false;
    bool renderFront = false;
    float gamma = 1.0f;
    bool devPanelOn = false;
    bool relativeWanted = false;
    bool pointerFree = false;
    bool pointerOverPanel = false;
    void applyCursor();
    void restoreLocalGameHeldState();
    unsigned sceneFbo = 0, sceneTex = 0, sceneDepth = 0;
    int sceneW = 0, sceneH = 0;
    void devInsets(int& right, int& bottom) const;
    void ensureSceneTarget();
    void bindSceneTarget();
    bool mouseEnabled = true;
    bool textInputActive = false;
    std::vector<RemoteInput> remoteQueue;
    std::mutex remoteMutex;
    bool mouseWanted = true, softwareCursor = false;
};

// The framebuffer frames render into: 0 (the window) or the developer
// panel's scene target. Renderer passes that restore a binding use it.
extern unsigned g_sceneFramebuffer;
