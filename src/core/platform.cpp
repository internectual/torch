#include "core/platform.h"
#include "vision/gl_stream.h"
#include "core/input_parity.h"
#include "core/frame_telemetry.h"
#include "core/timer.h"
#include <SDL3/SDL.h>
#include <GL/glew.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string_view>

struct Platform::Impl {
    SDL_Window* window = nullptr;
    SDL_GLContext glContext = nullptr;
    SDL_Joystick* joystick = nullptr;
    SDL_JoystickID joystickId = 0;
    bool running = false;
    uint64_t frameCount = 0;
    ResizeCallback resizeCb;
};

static void openFirstJoystick(SDL_Joystick*& current, SDL_JoystickID& currentId, InputState& input) {
    if (current) return;
    int count = 0;
    SDL_JoystickID* devices = SDL_GetJoysticks(&count);
    for (int i = 0; devices && i < count; ++i) {
        SDL_Joystick* joystick = SDL_OpenJoystick(devices[i]);
        if (!joystick) continue;
        current = joystick;
        currentId = SDL_GetJoystickID(joystick);
        input.joystickConnected = true;
        std::fill(std::begin(input.joystickAxes), std::end(input.joystickAxes), 0.0f);
        std::fill(std::begin(input.joystickButtons), std::end(input.joystickButtons), false);
        std::fill(std::begin(input.consumedJoystickButtons), std::end(input.consumedJoystickButtons), false);
        std::fill(std::begin(input.consumedJoystickAxes), std::end(input.consumedJoystickAxes), false);
        input.joystickButtonPressQueue.clear();
        input.joystickHat = 0;
        input.consumedJoystickHat = false;
        for (int axis = 0; axis < std::min(SDL_GetNumJoystickAxes(joystick), JoystickInput::MaxAxes); ++axis) {
            Sint16 value = 0;
            if (SDL_GetJoystickAxisInitialState(joystick, axis, &value))
                input.joystickAxes[axis] = JoystickInput::normalizeAxis(value);
        }
        for (int button = 0; button < std::min(SDL_GetNumJoystickButtons(joystick), JoystickInput::MaxButtons); ++button)
            input.joystickButtons[button] = SDL_GetJoystickButton(joystick, button);
        if (SDL_GetNumJoystickHats(joystick) > 0)
            input.joystickHat = SDL_GetJoystickHat(joystick, 0);
        break;
    }
    SDL_free(devices);
}

static void closeJoystick(SDL_Joystick*& current, SDL_JoystickID& currentId, InputState& input) {
    if (current) SDL_CloseJoystick(current);
    current = nullptr;
    currentId = 0;
    input.joystickConnected = false;
    std::fill(std::begin(input.joystickAxes), std::end(input.joystickAxes), 0.0f);
    std::fill(std::begin(input.joystickButtons), std::end(input.joystickButtons), false);
    std::fill(std::begin(input.consumedJoystickButtons), std::end(input.consumedJoystickButtons), false);
    std::fill(std::begin(input.consumedJoystickAxes), std::end(input.consumedJoystickAxes), false);
    input.joystickButtonPressQueue.clear();
    input.joystickHat = 0;
    input.consumedJoystickHat = false;
}

Platform::Platform() : impl(new Impl) {}
Platform::~Platform() { shutdown(); delete impl; }

bool Platform::init(const PlatformConfig& config) {
#ifndef _WIN32
    // GLX requires the X11 backend on Linux.
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_JOYSTICK)) {
        fprintf(stderr, "SDL3 init failed: %s\n", SDL_GetError());
        return false;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    if (config.msaaSamples > 0) {
        SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 1);
        SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, config.msaaSamples);
    }

    SDL_WindowFlags flags = SDL_WINDOW_OPENGL;
    if (config.fullscreen) flags |= SDL_WINDOW_FULLSCREEN;
    flags |= SDL_WINDOW_RESIZABLE;

    impl->window = SDL_CreateWindow(config.title.c_str(), config.width, config.height, flags);
    if (!impl->window) {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return false;
    }
    SDL_RaiseWindow(impl->window);

    // Post-processing effects need GL 4.3 (ReShade's GLSL output is #version 430).
    // Ask for the newest core context first and fall back to the 3.3 baseline.
    static const int kVersions[][2] = {{4, 5}, {4, 3}, {3, 3}};
    for (const auto& v : kVersions) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v[0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v[1]);
        impl->glContext = SDL_GL_CreateContext(impl->window);
        if (impl->glContext) { glMajor = v[0]; glMinor = v[1]; break; }
    }
    if (!impl->glContext) {
        fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(impl->window);
        impl->window = nullptr;
        SDL_Quit();
        return false;
    }

    SDL_GL_SetSwapInterval(config.vsync ? 1 : 0);

    impl->running = true;
    running = true;
    mouseEnabled = true;
    SDL_SetJoystickEventsEnabled(true);
    openFirstJoystick(impl->joystick, impl->joystickId, inputState);
    return true;
}

void Platform::shutdown() {
    if (!impl) return;
    closeJoystick(impl->joystick, impl->joystickId, inputState);
    if (impl->glContext) SDL_GL_DestroyContext(impl->glContext);
    impl->glContext = nullptr;
    if (impl->window) SDL_DestroyWindow(impl->window);
    impl->window = nullptr;
    SDL_Quit();
    impl->running = false;
    running = false;
    mouseEnabled = false;
}

void Platform::restoreLocalGameHeldState() {
    if (!remoteInputMerged) return;
    // Strip the browser's held inputs before SDL and the desktop panel read them.
    for (size_t i = 0; i < std::size(remoteKeys); ++i)
        if (remoteKeys[i]) inputState.keysDown[i] = localGameKeys[i];
    for (size_t i = 0; i < std::size(remoteButtons); ++i)
        if (remoteButtons[i]) inputState.mouseButtons[i] = localGameButtons[i];
    remoteInputMerged = false;
}

bool Platform::processEvents() {
    restoreLocalGameHeldState();
    auto& local = localUiInput();
    if (localCanvas) {
        inputState.mouseDeltaX = inputState.mouseDeltaY = inputState.mouseWheel = 0;
        inputState.textInput.clear();
        inputState.keyPressQueue.clear();
        inputState.keyRepeatQueue.clear();
        inputState.focusLost = false;
    }
    local.mouseDeltaX = 0;
    local.mouseDeltaY = 0;
    local.mouseWheel = 0;
    local.textInput.clear();
    local.keyPressQueue.clear();
    local.keyRepeatQueue.clear();
    local.joystickButtonPressQueue.clear();
    local.focusLost = false;

    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                running = false;
                return false;
            case SDL_EVENT_TEXT_INPUT:
                local.textInput += e.text.text;
                break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.scancode == SDL_SCANCODE_PRINTSCREEN) {
                    if (!e.key.repeat && onPrintScreen) onPrintScreen();
                    break;
                }
                if ((e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER) && (e.key.mod & SDL_KMOD_ALT) &&
                    onToggleFullscreen) {
                    if (!e.key.repeat) onToggleFullscreen();
                    break;
                }
                if (e.key.scancode >= 0 && e.key.scancode < 512) {
                    const bool wasDown = local.keysDown[e.key.scancode];
                    local.keysDown[e.key.scancode] = true;
                    if (!wasDown) local.keyPressQueue.push_back(e.key.scancode);
                    else if (e.key.repeat) local.keyRepeatQueue.push_back(e.key.scancode);
                }
                break;
            case SDL_EVENT_KEY_UP:
                if (e.key.scancode >= 0 && e.key.scancode < 512) {
                    local.keysDown[e.key.scancode] = false;
                    if (localCanvas || !remoteKeys[e.key.scancode])
                        local.consumedSc[e.key.scancode] = false;
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (!mouseEnabled) break;
                local.mouseX = e.button.x;
                local.mouseY = e.button.y;
                if (e.button.button > 0 && e.button.button < 8) {
                    local.mouseButtons[e.button.button] = true;
                    local.physicalMouseButtons[e.button.button] = true;
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (!mouseEnabled) break;
                local.mouseX = e.button.x;
                local.mouseY = e.button.y;
                if (e.button.button > 0 && e.button.button < 8) {
                    local.mouseButtons[e.button.button] = false;
                    local.physicalMouseButtons[e.button.button] = false;
                    if (localCanvas || !remoteButtons[e.button.button])
                        local.consumedMouse[e.button.button] = false;
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (!mouseEnabled) break;
                local.mouseDeltaX += e.motion.xrel;
                local.mouseDeltaY += e.motion.yrel;
                local.mouseX = e.motion.x;
                local.mouseY = e.motion.y;
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                if (!mouseEnabled) break;
                local.mouseX = e.wheel.mouse_x;
                local.mouseY = e.wheel.mouse_y;
                // SDL3 reports natural-scrolling devices as flipped. Convert
                // that back to the physical wheel direction expected by the
                // Torque input map, so weapon cycling stays consistent.
                local.mouseWheel += mouseWheelDelta(
                    e.wheel.y, e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED);
                break;
            case SDL_EVENT_JOYSTICK_ADDED:
                if (!impl->joystick) openFirstJoystick(impl->joystick, impl->joystickId, local);
                break;
            case SDL_EVENT_JOYSTICK_REMOVED:
                if (impl->joystick && e.jdevice.which == impl->joystickId) {
                    closeJoystick(impl->joystick, impl->joystickId, local);
                    openFirstJoystick(impl->joystick, impl->joystickId, local);
                }
                break;
            case SDL_EVENT_JOYSTICK_AXIS_MOTION:
                if (impl->joystick && e.jaxis.which == impl->joystickId &&
                    e.jaxis.axis < JoystickInput::MaxAxes)
                    local.joystickAxes[e.jaxis.axis] = JoystickInput::normalizeAxis(e.jaxis.value);
                break;
            case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
            case SDL_EVENT_JOYSTICK_BUTTON_UP:
                if (impl->joystick && e.jbutton.which == impl->joystickId &&
                    e.jbutton.button < JoystickInput::MaxButtons) {
                    const bool wasDown = local.joystickButtons[e.jbutton.button];
                    local.joystickButtons[e.jbutton.button] = e.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN;
                    if (e.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN && !wasDown)
                        local.joystickButtonPressQueue.push_back(e.jbutton.button);
                    if (e.type == SDL_EVENT_JOYSTICK_BUTTON_UP)
                        local.consumedJoystickButtons[e.jbutton.button] = false;
                }
                break;
            case SDL_EVENT_JOYSTICK_HAT_MOTION:
                if (impl->joystick && e.jhat.which == impl->joystickId && e.jhat.hat == 0) {
                    local.joystickHat = e.jhat.value;
                    if (e.jhat.value == SDL_HAT_CENTERED) local.consumedJoystickHat = false;
                }
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                // SDL does not guarantee key-up events while the window is
                // unfocused. Never carry movement, fire, or modifier state
                // into the next focus period.
                for (bool& down : local.keysDown) down = false;
                for (bool& consumed : local.consumedSc) consumed = false;
                for (bool& down : local.mouseButtons) down = false;
                for (bool& down : local.physicalMouseButtons) down = false;
                for (bool& consumed : local.consumedMouse) consumed = false;
                for (bool& down : local.joystickButtons) down = false;
                for (bool& consumed : local.consumedJoystickButtons) consumed = false;
                std::fill(std::begin(local.joystickAxes), std::end(local.joystickAxes), 0.0f);
                local.consumedJoystickHat = false;
                local.joystickHat = 0;
                local.focusLost = true;
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                // Some window systems drop the grab while focus is changing.
                // Restore gameplay capture when the window becomes active.
                if (relativeWanted) {
                    const bool capture = !localCanvas && !(devPanelOn && pointerFree);
                    SDL_SetWindowRelativeMouseMode(impl->window, capture);
                    SDL_SetWindowMouseGrab(impl->window, capture);
                }
                break;
            case SDL_EVENT_WINDOW_RESIZED:
                if (impl->resizeCb) {
                    if (devPanelOn) bindSceneTarget();
                    impl->resizeCb(drawableWidth(), drawableHeight());
                }
                break;
        }
    }
    if (impl->joystick && SDL_JoystickConnected(impl->joystick)) {
        for (int axis = 0; axis < std::min(SDL_GetNumJoystickAxes(impl->joystick), JoystickInput::MaxAxes); ++axis)
            local.joystickAxes[axis] = JoystickInput::normalizeAxis(SDL_GetJoystickAxis(impl->joystick, axis));
        for (int button = 0; button < std::min(SDL_GetNumJoystickButtons(impl->joystick), JoystickInput::MaxButtons); ++button) {
            local.joystickButtons[button] = SDL_GetJoystickButton(impl->joystick, button);
            if (!local.joystickButtons[button]) local.consumedJoystickButtons[button] = false;
        }
        if (SDL_GetNumJoystickHats(impl->joystick) > 0) {
            local.joystickHat = SDL_GetJoystickHat(impl->joystick, 0);
            if (local.joystickHat == SDL_HAT_CENTERED) local.consumedJoystickHat = false;
        }
    }
    impl->frameCount++;
    return true;
}

void Platform::injectRemoteInput(const RemoteInput& in) {
    std::lock_guard<std::mutex> lock(remoteMutex);
    if (remoteQueue.size() < 4096) remoteQueue.push_back(in);
}

void Platform::releaseRemoteInput() {
    std::lock_guard<std::mutex> lock(remoteMutex);
    remoteQueue.clear();
    RemoteInput release;
    release.kind = RemoteInput::Release;
    remoteQueue.push_back(release);
}

void Platform::setLocalCanvas(bool enabled) {
    if (enabled == localCanvas) return;
    restoreLocalGameHeldState();
    if (enabled) localInputState = inputState;
    localCanvas = enabled;
    // Do not turn an already-held local key/button into a browser gameplay action.
    inputState = InputState{};
    if (!enabled) {
        inputState.mouseX = localInputState.mouseX;
        inputState.mouseY = localInputState.mouseY;
    }
    setRelativeMouse(relativeWanted);
    applyCursor();
}

void Platform::drainRemoteInput(bool allow) {
    if (!remoteInputMerged) {
        // The desktop panel has already consumed any input it owns this frame.
        std::copy(std::begin(inputState.keysDown), std::end(inputState.keysDown), localGameKeys);
        std::copy(std::begin(inputState.mouseButtons), std::end(inputState.mouseButtons), localGameButtons);
        remoteInputMerged = true;
    }
    for (size_t i = 0; i < std::size(remoteKeys); ++i)
        inputState.keysDown[i] = localGameKeys[i] || remoteKeys[i];
    for (size_t i = 0; i < std::size(remoteButtons); ++i)
        inputState.mouseButtons[i] = localGameButtons[i] || remoteButtons[i];

    std::vector<RemoteInput> events;
    {
        std::lock_guard<std::mutex> lock(remoteMutex);
        events.swap(remoteQueue);
    }
    if (!allow) {
        events.clear();
        RemoteInput release;
        release.kind = RemoteInput::Release;
        events.push_back(release);
    }
    const auto setHeld = [](bool& remote, bool& merged, bool& consumed, bool local, bool down) {
        remote = down;
        merged = local || down;
        if (!merged) consumed = false;
    };
    for (const RemoteInput& e : events) {
        switch (e.kind) {
            case RemoteInput::Release:
                for (size_t i = 0; i < std::size(remoteKeys); ++i) {
                    if (!remoteKeys[i]) continue;
                    setHeld(remoteKeys[i], inputState.keysDown[i], inputState.consumedSc[i], localGameKeys[i], false);
                }
                for (size_t i = 0; i < std::size(remoteButtons); ++i) {
                    if (!remoteButtons[i]) continue;
                    setHeld(remoteButtons[i], inputState.mouseButtons[i], inputState.consumedMouse[i], localGameButtons[i], false);
                }
                break;
            case RemoteInput::Key:
                if (e.code > 0 && e.code < 512) {
                    const bool wasDown = inputState.keysDown[e.code];
                    setHeld(remoteKeys[e.code], inputState.keysDown[e.code], inputState.consumedSc[e.code],
                            localGameKeys[e.code], e.down);
                    if (e.down && !wasDown) inputState.keyPressQueue.push_back(e.code);
                }
                break;
            case RemoteInput::Button:
                if (e.code > 0 && e.code < 8) {
                    setHeld(remoteButtons[e.code], inputState.mouseButtons[e.code], inputState.consumedMouse[e.code],
                            localGameButtons[e.code], e.down);
                }
                break;
            case RemoteInput::Motion:
                if (e.hasPosition) {
                    inputState.mouseX = (int32_t)std::lround(std::clamp(e.fx, 0.0, 1.0) * (double)std::max(width() - 1, 0));
                    inputState.mouseY = (int32_t)std::lround(std::clamp(e.fy, 0.0, 1.0) * (double)std::max(height() - 1, 0));
                }
                inputState.mouseDeltaX += (int32_t)std::lround(e.dx);
                inputState.mouseDeltaY += (int32_t)std::lround(e.dy);
                break;
            case RemoteInput::Wheel:
                inputState.mouseWheel += (int32_t)std::lround(e.dy);
                break;
            case RemoteInput::Text:
                if (textInputActive) inputState.textInput += e.text;
                break;
        }
    }
}

// Gamma ramp for the finished frame: the back buffer is copied to a texture
// and redrawn through pow(c, 1/gamma).
static void applyGammaPass(int width, int height, float gamma) {
    static GLuint program = 0, tex = 0, vao = 0;
    static int texW = 0, texH = 0;
    static bool failed = false;
    if (failed || width <= 0 || height <= 0) return;
    if (!program) {
        const char* vs = "#version 330 core\nout vec2 uv;\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                         "uv=p;gl_Position=vec4(p*2.0-1.0,0.0,1.0);}";
        const char* fs = "#version 330 core\nin vec2 uv;out vec4 o;uniform sampler2D t;uniform float g;"
                         "void main(){vec3 c=texture(t,uv).rgb;o=vec4(pow(c,vec3(1.0/g)),1.0);}";
        auto compile = [](GLenum type, const char* src) {
            GLuint sh = glCreateShader(type);
            glShaderSource(sh, 1, &src, nullptr);
            glCompileShader(sh);
            GLint ok = 0;
            glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
            if (!ok) { glDeleteShader(sh); return GLuint(0); }
            return sh;
        };
        GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
        if (!v || !f) { failed = true; fprintf(stderr, "gamma pass: shader compile failed\n"); return; }
        program = glCreateProgram();
        glAttachShader(program, v);
        glAttachShader(program, f);
        glLinkProgram(program);
        glDeleteShader(v);
        glDeleteShader(f);
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) { failed = true; fprintf(stderr, "gamma pass: link failed\n"); return; }
        glGenVertexArrays(1, &vao);
        glGenTextures(1, &tex);
    }
    GLint prevProgram = 0, prevTex = 0, prevVao = 0, prevActive = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    const GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
                    cull = glIsEnabled(GL_CULL_FACE), scissor = glIsEnabled(GL_SCISSOR_TEST);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (texW != width || texH != height) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        texW = width; texH = height;
    }
    glReadBuffer(GL_BACK);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST);
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "t"), 0);
    glUniform1f(glGetUniformLocation(program, "g"), gamma);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray((GLuint)prevVao);
    glUseProgram((GLuint)prevProgram);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    glActiveTexture((GLenum)prevActive);
    if (blend) glEnable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

void Platform::swapBuffers() {
    int winPxW = 0, winPxH = 0;
    if (impl->window) SDL_GetWindowSizeInPixels(impl->window, &winPxW, &winPxH);
    // The web player mirrors the canvas only: it ends here, before the dev panel.
    if (devPanelOn && sceneFbo && !renderFront) GLS::Stream::get().frameEnd(sceneFbo, sceneW, sceneH);
    else GLS::Stream::get().frameEnd(0, winPxW, winPxH);
    if (devPanelOn && sceneFbo && !renderFront) {
        if (localCanvas && onLocalCanvasDraw) { bindSceneTarget(); onLocalCanvasDraw(); }
        // Copy the frame to the window's upper-left, then draw the panel
        // around it in window space.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        g_sceneFramebuffer = 0;
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, winPxW, winPxH);
        glClearColor(0.11f, 0.12f, 0.14f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sceneFbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, sceneW, sceneH, 0, winPxH - sceneH, sceneW, winPxH,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (std::fabs(gamma - 1.0f) > 0.005f) applyGammaPass(winPxW, winPxH, std::max(gamma, 0.1f));
        if (onDevPanelDraw) onDevPanelDraw(windowWidth(), windowHeight(), winPxW, winPxH);
        if (onFrameComposed) onFrameComposed();
    } else {
        if (!renderFront && std::fabs(gamma - 1.0f) > 0.005f && impl->window)
            applyGammaPass(winPxW, winPxH, std::max(gamma, 0.1f));
        if (localCanvas && onLocalCanvasDraw) onLocalCanvasDraw();
    }
    auto& telemetry = FrameTelemetry::get();
    const bool measuring = telemetry.enabled();
    const double swapStart = measuring ? Timer::now() : 0.0;
    // Opt-in for offscreen benchmarks: report completed work, not just how
    // quickly the driver queues frames. The wait is charged to swap_ms.
    static const bool syncTiming = [] {
        const char* setting = std::getenv("TORCH_FRAMETIMING_SYNC_GL");
        return setting && std::string_view(setting) == "1";
    }();
    if (measuring && syncTiming) glFinish();
    if (renderFront) {
        glFlush();
    } else {
        SDL_GL_SwapWindow(impl->window);
    }
    if (measuring) {
        const double swapEnd = Timer::now();
        telemetry.frameEnd(swapEnd, (swapEnd - swapStart) * 1000.0);
    }
    GLS::Stream::get().frameStart();
    if (devPanelOn) bindSceneTarget();
}
std::pair<int, int> Platform::desktopSize() const {
    if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay()))
        return {mode->w, mode->h};
    return {width(), height()};
}
std::vector<std::pair<int, int>> Platform::displayModes() const {
    std::vector<std::pair<int, int>> modes;
    int count = 0;
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    if (SDL_DisplayMode** list = SDL_GetFullscreenDisplayModes(display, &count)) {
        for (int i = 0; i < count; ++i)
            modes.emplace_back(list[i]->w, list[i]->h);
        SDL_free(list);
    }
    std::sort(modes.begin(), modes.end());
    modes.erase(std::unique(modes.begin(), modes.end()), modes.end());
    return modes;
}
void Platform::setRenderFront(bool front) {
    renderFront = front;
    glDrawBuffer(front ? GL_FRONT : GL_BACK);
}
bool Platform::isRunning() const { return running; }
bool Platform::hasJoystick() const {
    return impl && impl->joystick && SDL_JoystickConnected(impl->joystick);
}

unsigned g_sceneFramebuffer = 0;

int32_t Platform::windowWidth() const {
    int w; SDL_GetWindowSize(impl->window, &w, nullptr); return w;
}

int32_t Platform::windowHeight() const {
    int h; SDL_GetWindowSize(impl->window, nullptr, &h); return h;
}

void Platform::devInsets(int& right, int& bottom) const {
    const int w = windowWidth(), h = windowHeight();
    right = std::clamp((int)(w * 0.28f), 360, 560);
    bottom = std::clamp((int)(h * 0.30f), 200, 360);
    // A window too small to share is left to the game.
    if (w - right < 320 || h - bottom < 240) right = bottom = 0;
}

int32_t Platform::devPanelRightWidth() const {
    int r = 0, b = 0;
    if (devPanelOn) devInsets(r, b);
    return r;
}

int32_t Platform::devPanelBottomHeight() const {
    int r = 0, b = 0;
    if (devPanelOn) devInsets(r, b);
    return b;
}

int32_t Platform::width() const { return windowWidth() - devPanelRightWidth(); }

int32_t Platform::height() const { return windowHeight() - devPanelBottomHeight(); }

int32_t Platform::drawableWidth() const {
    int w = 1, uw = 1;
    if (impl->window) {
        SDL_GetWindowSizeInPixels(impl->window, &w, nullptr);
        SDL_GetWindowSize(impl->window, &uw, nullptr);
    }
    const float density = uw > 0 ? (float)w / (float)uw : 1.0f;
    return std::max(1, w - (int)std::lround(devPanelRightWidth() * density));
}

int32_t Platform::drawableHeight() const {
    int h = 1, uh = 1;
    if (impl->window) {
        SDL_GetWindowSizeInPixels(impl->window, nullptr, &h);
        SDL_GetWindowSize(impl->window, nullptr, &uh);
    }
    const float density = uh > 0 ? (float)h / (float)uh : 1.0f;
    return std::max(1, h - (int)std::lround(devPanelBottomHeight() * density));
}

void Platform::ensureSceneTarget() {
    const int w = drawableWidth(), h = drawableHeight();
    if (sceneFbo && sceneW == w && sceneH == h) return;
    if (!sceneFbo) {
        glGenFramebuffers(1, &sceneFbo);
        glGenTextures(1, &sceneTex);
        glGenRenderbuffers(1, &sceneDepth);
    }
    GLint prevTex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glBindTexture(GL_TEXTURE_2D, sceneTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prevTex);
    glBindRenderbuffer(GL_RENDERBUFFER, sceneDepth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, sceneFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneTex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, sceneDepth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fprintf(stderr, "dev panel: scene framebuffer incomplete\n");
    sceneW = w; sceneH = h;
}

void Platform::bindSceneTarget() {
    if (devPanelOn) {
        ensureSceneTarget();
        glBindFramebuffer(GL_FRAMEBUFFER, sceneFbo);
        g_sceneFramebuffer = sceneFbo;
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        g_sceneFramebuffer = 0;
    }
}

void Platform::setDevPanelEnabled(bool on) {
    if (on == devPanelOn || !impl->window) return;
    devPanelOn = on;
    if (!on) pointerOverPanel = false;
    applyCursor();
    int r = 0, b = 0;
    if (on) devInsets(r, b);
    if (on && r == 0) { devPanelOn = false; return; }
    bindSceneTarget();
    if (impl->resizeCb) impl->resizeCb(drawableWidth(), drawableHeight());
}

float Platform::aspect() const { return (float)width() / (float)height(); }
double Platform::time() const { return SDL_GetTicks() / 1000.0; }
uint64_t Platform::frameCount() const { return impl->frameCount; }

void Platform::setTitle(const char* title) { SDL_SetWindowTitle(impl->window, title); }
bool Platform::setVideoMode(int32_t width, int32_t height, bool fullscreen, bool vsync) {
    if (!impl->window || width <= 0 || height <= 0) return false;
    // SDL3 calls return true on success.
    if (fullscreen) {
        // An exclusive mode of the requested size, or the desktop mode when
        // the display has nothing close.
        SDL_DisplayMode mode;
        const SDL_DisplayID display = SDL_GetDisplayForWindow(impl->window);
        if (SDL_GetClosestFullscreenDisplayMode(display, width, height, 0.0f, false, &mode))
            SDL_SetWindowFullscreenMode(impl->window, &mode);
        else
            SDL_SetWindowFullscreenMode(impl->window, nullptr);
        if (!SDL_SetWindowFullscreen(impl->window, true)) return false;
    } else {
        if (!SDL_SetWindowFullscreen(impl->window, false)) return false;
        SDL_SyncWindow(impl->window);
        if (!SDL_SetWindowSize(impl->window, width, height)) return false;
    }
    SDL_SyncWindow(impl->window);
    SDL_GL_SetSwapInterval(vsync ? 1 : 0);
    if (impl->resizeCb)
        impl->resizeCb(drawableWidth(), drawableHeight());
    return true;
}
void Platform::setVSync(bool vsync) {
    if (impl->window) SDL_GL_SetSwapInterval(vsync ? 1 : 0);
}
void Platform::showMouse(bool show) {
    mouseWanted = show;
    applyCursor();
}
void Platform::applyCursor() {
    if (localCanvas || hardwareCursorVisible(mouseWanted, softwareCursor, devPanelOn, pointerOverPanel))
        SDL_ShowCursor();
    else
        SDL_HideCursor();
}
void Platform::setClipboardText(const std::string& text) { SDL_SetClipboardText(text.c_str()); }
void Platform::setDevPanelPointerOver(bool over) {
    if (over == pointerOverPanel) return;
    pointerOverPanel = over;
    applyCursor();
}
void Platform::setSoftwareCursor(bool on) {
    if (on == softwareCursor) return;
    softwareCursor = on;
    applyCursor();
}
bool Platform::enableMouse() {
    if (!impl->window) return false;
    mouseEnabled = true;
    return true;
}
bool Platform::disableMouse() {
    if (!impl->window) return false;
    mouseEnabled = false;
    std::fill(std::begin(localGameButtons), std::end(localGameButtons), false);
    std::fill(std::begin(remoteButtons), std::end(remoteButtons), false);
    for (bool& down : inputState.mouseButtons) down = false;
    for (bool& consumed : inputState.consumedMouse) consumed = false;
    inputState.mouseDeltaX = 0;
    inputState.mouseDeltaY = 0;
    inputState.mouseWheel = 0;
    return true;
}
void Platform::setMousePos(int32_t x, int32_t y) {
    if (!localCanvas) SDL_WarpMouseInWindow(impl->window, x, y);
    // The pointer is there now, before the warp's motion event arrives.
    inputState.mouseX = x;
    inputState.mouseY = y;
}
void Platform::setRelativeMouse(bool relative) {
    relativeWanted = relative;
    const bool capture = relative && !localCanvas && !(devPanelOn && pointerFree);
    SDL_SetWindowRelativeMouseMode(impl->window, capture);
    SDL_SetWindowMouseGrab(impl->window, capture);
}
void Platform::setDevPanelPointerFree(bool free) {
    if (free == pointerFree) return;
    pointerFree = free;
    if (!relativeWanted) return;
    const bool capture = !localCanvas && !(devPanelOn && free);
    SDL_SetWindowRelativeMouseMode(impl->window, capture);
    SDL_SetWindowMouseGrab(impl->window, capture);
    applyCursor();
}
bool Platform::isRelativeMouse() const { return localCanvas ? relativeWanted : impl->window && SDL_GetWindowRelativeMouseMode(impl->window); }

void* Platform::nativeWindow() { return impl->window; }
void* Platform::nativeGLContext() { return impl->glContext; }

void Platform::setResizeCallback(ResizeCallback cb) { impl->resizeCb = std::move(cb); }

void Platform::startTextInput() { textInputActive = true; SDL_StartTextInput(impl->window); }
void Platform::stopTextInput() { textInputActive = false; SDL_StopTextInput(impl->window); }
