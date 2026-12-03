// The TSShow shape viewer, after game/showTSShape.cc. The camera and the
// shapes live in Torque space (z up); drawing converts to the renderer's y up.
#include "game/show_tool.h"
#include "core/console.h"
#include "core/engine.h"
#include "core/math.h"
#include "fs/file_system.h"
#include "fs/path_policy.h"
#include "game/game.h"
#include "render/dts_loader.h"
#include "render/gui_renderer.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "script/script_engine.h"
#include "sim/net_object.h"
#include "script/torquescript.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <strings.h>
#include <vector>

namespace ShowTool {
namespace {

using Args = std::vector<VMValue>;

struct Thread {
    int sequence = 0;
    float pos = 0.0f;   // 0..1 of the sequence
    float scale = 1.0f; // time scale
    bool play = true;
    // transitionToSequence: blend from the frozen pose of `fromSequence`.
    int fromSequence = -1;
    float fromPos = 0.0f, elapsed = 0.0f, duration = 0.0f;
};

struct Shape {
    std::string name;
    DTSShape shape;
    Point3F feet{};        // the shape's origin, Torque space
    MatrixF rotation;      // its rotation about its origin, Torque space
    std::vector<Thread> threads;
    bool addGround = false;   // showToggleRoot: the root's ground motion moves the shape
    bool stayGrounded = true; // showToggleStick: snap to the terrain
    float timeScale = 1.0f;
};

std::vector<std::unique_ptr<Shape>> g_shapes;
Shape* g_current = nullptr;

// The camera (showPitch / showYaw are its rotation).
Point3F g_camPos{10, 10, 10};
float g_camPitch = 0.0f, g_camYaw = 0.0f;
bool g_orbit = false;
float g_orbitDist = 10.0f, g_minOrbitDist = 1.0f;
constexpr float kMaxOrbitASin = 0.2f;
constexpr float kInitialShowDistance = 20.0f;
bool g_keyboardControlsShape = false;
float g_turnLeft = 0.0f, g_turnRight = 0.0f;
// Lighting: the light direction (toward the light, Torque space) and the
// ambient and diffuse colours the TSShowLightDlg sliders set.
Point3F g_lightDir{0.57f, 0.57f, -0.57f};
float g_amb[3] = {0.7f, 0.7f, 0.7f}, g_diff[3] = {0.9f, 0.9f, 0.9f};
float g_emapAlpha = 0.0f;
bool g_lightingSlidersInit = false;

TorqueScript* ts() { return ScriptEngine::exists() ? ScriptEngine::instance().ts() : nullptr; }
float globalFloat(const char* name, float fallback) {
    auto* t = ts();
    if (!t) return fallback;
    const std::string v = t->getGlobal(name).toString();
    return v.empty() ? fallback : (float)std::atof(v.c_str());
}
bool globalBool(const char* name, bool fallback) {
    auto* t = ts();
    if (!t) return fallback;
    const std::string v = t->getGlobal(name).toString();
    return v.empty() ? fallback : (std::atoi(v.c_str()) != 0 || strcasecmp(v.c_str(), "true") == 0);
}
GuiControl* control(const char* name) {
    return Engine::instance().hasGuiRenderer() ? Engine::instance().guiRenderer().findControl(name) : nullptr;
}

// The camera's axes (EulerF(pitch, 0, yaw)): column 0 right, 1 forward, 2 up.
void cameraAxes(Point3F& right, Point3F& forward, Point3F& up) {
    const float cp = std::cos(g_camPitch), sp = std::sin(g_camPitch);
    const float cy = std::cos(g_camYaw), sy = std::sin(g_camYaw);
    right = {cy, sy, 0};
    forward = {-sy * cp, cy * cp, sp};
    up = {sy * sp, -cy * sp, cp};
}

Point3F add(Point3F a, Point3F b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Point3F sub(Point3F a, Point3F b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Point3F mul(Point3F a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Point3F a, Point3F b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// The renderer's model matrix (y up) for a shape at feet/rotation.
MatrixF modelMatrix(const Shape& s) {
    // Torque (x, y, z) -> y up (x, z, -y): basis * torque * basis^-1.
    MatrixF basis;
    basis.m[0][0] = 1; basis.m[0][1] = 0; basis.m[0][2] = 0;
    basis.m[1][0] = 0; basis.m[1][1] = 0; basis.m[1][2] = 1;
    basis.m[2][0] = 0; basis.m[2][1] = -1; basis.m[2][2] = 0;
    MatrixF torque = s.rotation;
    torque.m[0][3] = s.feet.x; torque.m[1][3] = s.feet.y; torque.m[2][3] = s.feet.z;
    const MatrixF world = basis * torque * basis.inverse();
    return world * (s.shape.nativeDTS ? Math::nativeDtsFrame() : MatrixF{}) * s.shape.upOrientation();
}

// The shape's bounds centre in Torque space (the orbit point).
Point3F centerOf(const Shape& s) {
    const Point3F y = modelMatrix(s).transform(s.shape.boundsCenter());
    return {y.x, -y.z, y.y};
}

float terrainHeightAt(float x, float y, bool& found) {
    found = false;
    if (!Engine::instance().hasGame() || !Engine::instance().game().hasWorld()) return 0.0f;
    const float h = Engine::instance().game().world().getTerrainHeight(x, -y);
    found = std::isfinite(h) && h > -1e6f;
    return h;
}

// ShowTSShape::setPosition: on the terrain when sticking to it.
void setPosition(Shape& s, Point3F p) {
    if (s.stayGrounded) {
        bool found = false;
        const float h = terrainHeightAt(p.x, p.y, found);
        if (found) p.z = h;
    }
    s.feet = p;
}

void orbitShape(Shape& s, bool useCurrentDist) {
    g_minOrbitDist = std::max(0.01f, s.shape.boundsRadius());
    g_orbit = true;
    if (!useCurrentDist) {
        Point3F right, forward, up;
        cameraAxes(right, forward, up);
        g_orbitDist = dot(forward, sub(centerOf(s), g_camPos));
    }
    g_orbitDist = std::max(g_orbitDist, g_minOrbitDist);
}

float sequenceDuration(const Shape& s, int seq) {
    if (seq < 0 || seq >= (int)s.shape.animations.size()) return 0.0f;
    return s.shape.animations[(size_t)seq].duration;
}

void newThread(Shape& s) {
    if (s.shape.animations.empty()) return;
    s.threads.push_back(Thread{});
}

int selectedThread() {
    GuiControl* list = control("threadList");
    return list ? list->selectedRow : -1;
}

void setSliderValue(GuiControl* slider, float value) {
    if (!slider) return;
    slider->sliderValue = std::clamp(value, slider->sliderMin, slider->sliderMax);
}

// showUpdateThreadControl: the thread and sequence lists follow the current shape.
void updateThreadControl() {
    GuiControl* threadList = control("threadList");
    GuiControl* sequenceList = control("sequenceList");
    if (!threadList || !sequenceList) return;
    if (!g_current) {
        threadList->listRows.clear(); threadList->listRowIds.clear(); threadList->selectedRow = -1;
        sequenceList->listRows.clear(); sequenceList->listRowIds.clear(); sequenceList->selectedRow = -1;
        return;
    }
    const int count = (int)g_current->threads.size();
    if (count != (int)threadList->listRows.size()) {
        threadList->listRows.clear();
        threadList->listRowIds.clear();
        for (int i = 0; i < count; ++i) {
            threadList->listRows.push_back(std::to_string(i));
            threadList->listRowIds.push_back(i);
        }
    }
    if (threadList->listRows.empty()) threadList->selectedRow = -1;
    else if (threadList->selectedRow < 0 || threadList->selectedRow >= count) threadList->selectedRow = 0;
    const int th = threadList->selectedRow;

    const auto& animations = g_current->shape.animations;
    bool same = sequenceList->listRows.size() == animations.size();
    for (size_t i = 0; same && i < animations.size(); ++i) same = sequenceList->listRows[i] == animations[i].name;
    if (!same) {
        sequenceList->listRows.clear();
        sequenceList->listRowIds.clear();
        for (size_t i = 0; i < animations.size(); ++i) {
            sequenceList->listRows.push_back(animations[i].name);
            sequenceList->listRowIds.push_back((int)i);
        }
    }
    sequenceList->selectedRow = th < 0 ? -1 : g_current->threads[(size_t)th].sequence;

    if (GuiControl* text = control("showScaleValue"); text && th >= 0) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "scale = %2.2f", g_current->threads[(size_t)th].scale);
        text->text = buffer;
    }
}

// setDetailSlider: the slider spans the current shape's detail levels.
void setDetailSlider() {
    GuiControl* slider = control("showDetailSlider");
    if (!g_current || !slider) return;
    const int count = (int)g_current->shape.details.size();
    slider->sliderMin = 0.0f;
    slider->sliderMax = -0.01f + (float)count;
    slider->sliderTicks = count;
    slider->sliderValue = 0.0f;
}

void loadShape(const std::string& requested) {
    auto& fs = Engine::instance().fs();
    std::string path = requested;
    if (!fs.fileExists(path.c_str()) && fs.fileExists(("shapes/" + requested).c_str())) path = "shapes/" + requested;
    if (!TorchPath::isSafeLogicalPath(path.c_str()) || !fs.fileExists(path.c_str())) return;
    // Before loading the shape, its script (name.cs).
    if (path.size() > 4 && strcasecmp(path.c_str() + path.size() - 4, ".dts") == 0) {
        const std::string script = path.substr(0, path.size() - 4) + ".cs";
        if (fs.fileExists(script.c_str()))
            if (auto* t = ts()) t->callFunction("exec", {VMValue(script)});
    }
    auto shape = std::make_unique<Shape>();
    shape->name = path;
    const auto data = fs.read(path.c_str());
    shape->shape.name = path;
    if (data.empty() || !shape->shape.load(data.data(), data.size())) return;
    // A TSShapeConstructor's sequences for this shape.
    if (Engine::instance().hasGame()) {
        std::vector<std::string> sequences;
        for (const auto& [name, object] : ScriptEngine::instance().objects) {
            if (!object || strcasecmp(object->className.c_str(), "TSShapeConstructor") != 0) continue;
            const std::string base = Fields::string(object, "baseShape");
            if (base.empty() || !(strcasecmp(base.c_str(), path.c_str()) == 0 ||
                                  (path.size() > base.size() &&
                                   strcasecmp(path.c_str() + path.size() - base.size(), base.c_str()) == 0)))
                continue;
            for (int i = 0; i < 127; ++i) {
                const std::string entry = Fields::string(object, ("sequence" + std::to_string(i)).c_str());
                if (entry.empty()) break;
                sequences.push_back(entry);
            }
        }
        if (!sequences.empty()) Engine::instance().game().importShapeSequences(shape->shape, path, sequences);
    }
    newThread(*shape);
    Point3F right, forward, up;
    cameraAxes(right, forward, up);
    setPosition(*shape, add(g_camPos, mul(forward, kInitialShowDistance)));
    g_current = shape.get();
    g_shapes.push_back(std::move(shape));
    orbitShape(*g_current, false);
}

// ShowTSShape::handleMovement: true when the orbit camera took the movement.
bool handleMovement(float left, float right, float forward, float backward, float upSpeed, float down, float delta) {
    if (!g_current) return false;
    // Turn the shape.
    const float turn = (g_turnRight - g_turnLeft) * delta * 0.1f;
    if (turn != 0.0f) {
        MatrixF z;
        z.setRotationZ(turn);
        g_current->rotation = g_current->rotation * z;
    }
    if (g_keyboardControlsShape) {
        Point3F rightAxis, forwardAxis, upAxis;
        cameraAxes(rightAxis, forwardAxis, upAxis);
        Point3F p = g_current->feet;
        Point3F v{rightAxis.x, rightAxis.y, 0};
        float l = std::sqrt(v.x * v.x + v.y * v.y);
        if (l > 0.0f) v = mul(v, 1.0f / l);
        p = add(p, mul(v, (right - left) * delta));
        if (!g_orbit) g_camPos = add(g_camPos, mul(v, (right - left) * delta));
        v = {forwardAxis.x, forwardAxis.y, 0};
        l = std::sqrt(v.x * v.x + v.y * v.y);
        if (l > 0.0f) v = mul(v, 1.0f / l);
        p = add(p, mul(v, (forward - backward) * delta));
        if (!g_orbit) g_camPos = add(g_camPos, mul(v, (forward - backward) * delta));
        p.z += (upSpeed - down) * delta;
        if (!g_orbit) g_camPos.z += (upSpeed - down) * delta;
        setPosition(*g_current, p);
        if (g_orbit) left = right = forward = backward = upSpeed = down = 0.0f;
    }
    if (!g_orbit) return false;
    g_orbitDist = std::max(g_orbitDist - (forward - backward) * delta, g_minOrbitDist);
    const float invD = g_orbitDist > 0.001f ? 1.0f / g_orbitDist : 0.0f;
    const float xr = std::clamp((upSpeed - down) * invD * delta, -kMaxOrbitASin, kMaxOrbitASin);
    const float zr = std::clamp((left - right) * invD * delta, -kMaxOrbitASin, kMaxOrbitASin);
    g_camPitch += std::asin(xr);
    g_camYaw += std::asin(zr);
    Point3F rightAxis, forwardAxis, upAxis;
    cameraAxes(rightAxis, forwardAxis, upAxis);
    g_camPos = sub(centerOf(*g_current), mul(forwardAxis, g_orbitDist));
    return true;
}

// TSShapeInstance ground transform at a sequence position (identity when the
// sequence has no ground frames).
MatrixF groundAt(const Shape& s, const Thread& t) {
    MatrixF m;
    if (t.sequence < 0 || t.sequence >= (int)s.shape.animations.size()) return m;
    const auto& a = s.shape.animations[(size_t)t.sequence];
    if (a.groundTranslations.empty()) return m;
    const size_t frame = std::min(a.groundTranslations.size() - 1,
                                  (size_t)(t.pos * (float)a.groundTranslations.size()));
    // The loader keeps shape-space (y/z swapped) data: back to Torque space.
    const Point3F tr = a.groundTranslations[frame];
    const QuatF q = a.groundRotations[frame];
    m = QuatF{q.x, q.z, q.y, q.w}.toMatrix();
    m.m[0][3] = tr.x; m.m[1][3] = tr.z; m.m[2][3] = tr.y;
    return m;
}

void advanceShape(Shape& s, float dt) {
    for (auto& t : s.threads) {
        const float before = t.pos;
        const MatrixF groundBefore = groundAt(s, t);
        const float duration = sequenceDuration(s, t.sequence);
        if (t.fromSequence >= 0) {
            t.elapsed += dt;
            if (t.elapsed >= t.duration) t.fromSequence = -1;
        }
        if (t.play && duration > 0.0f) {
            t.pos += t.scale * dt * s.timeScale / duration;
            const bool cyclic = s.shape.animations[(size_t)t.sequence].looping;
            if (cyclic) t.pos -= std::floor(t.pos);
            else t.pos = std::clamp(t.pos, 0.0f, 1.0f);
        }
        // showToggleRoot: the ground motion between the positions moves the shape.
        if (s.addGround && t.pos != before) {
            const MatrixF delta = groundBefore.inverse() * groundAt(s, t);
            MatrixF placed = s.rotation;
            placed.m[0][3] = s.feet.x; placed.m[1][3] = s.feet.y; placed.m[2][3] = s.feet.z;
            placed = placed * delta;
            s.rotation = placed;
            const Point3F p{placed.m[0][3], placed.m[1][3], placed.m[2][3]};
            s.rotation.m[0][3] = s.rotation.m[1][3] = s.rotation.m[2][3] = 0.0f;
            setPosition(s, p);
        }
    }
}

std::string arg(const Args& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); }

// ShowInit: the names after -show on the command line (their directories
// dropped) load once the show starts; the arguments are blanked so the
// scripts do not see them again.
std::vector<std::string> g_loadQueue;
bool g_commandLineRead = false;
void readCommandLine() {
    if (g_commandLineRead) return;
    auto* t = ts();
    if (!t) return;
    g_commandLineRead = true;
    const int argc = t->getGlobal("$Game::argc").toInt();
    bool show = false;
    for (int i = 1; i < argc; ++i) {
        const std::string key = "$Game::argv[" + std::to_string(i) + "]";
        std::string value = t->getGlobal(key).toString();
        if (show && !value.empty() && value[0] == '-') break;
        if (value == "-show") { show = true; continue; }
        if (!show) continue;
        const size_t slash = value.find_last_of("/\\");
        if (slash != std::string::npos) value = value.substr(slash + 1);
        g_loadQueue.push_back(value);
        t->setGlobal(key, VMValue(""));
    }
}

} // namespace

bool hasShapes() { return !g_shapes.empty(); }

void advance(float dt) {
    readCommandLine();
    // The queued shapes load when the show view is up.
    if (!g_loadQueue.empty() && Engine::instance().hasGuiRenderer() && control("TSShowGui")) {
        const auto queue = std::move(g_loadQueue);
        g_loadQueue.clear();
        for (const auto& name : queue) loadShape(name);
        updateThreadControl();
        setDetailSlider();
    }
    // showPitch / showYaw are the camera's rotation; a script may set them.
    if (auto* t = ts()) {
        g_camPitch = globalFloat("$showPitch", g_camPitch);
        g_camYaw = globalFloat("$showYaw", g_camYaw);
        (void)t;
    }
    for (auto& s : g_shapes) advanceShape(*s, dt);

    // The thread position slider follows a playing thread and drives a stopped one.
    GuiControl* slider = control("threadPosition");
    const int th = selectedThread();
    bool inTransition = false;
    if (g_current && slider && th >= 0 && th < (int)g_current->threads.size()) {
        Thread& t = g_current->threads[(size_t)th];
        if (t.play) setSliderValue(slider, t.pos);
        else t.pos = std::clamp(slider->sliderValue, 0.0f, 1.0f);
        inTransition = t.fromSequence >= 0;
    }
    if (GuiControl* signal = control("transitionSignal")) signal->text = inTransition ? "T" : " ";

    // The lighting dialog's sliders.
    const char* names[7] = {"emapAlpha", "ambR", "ambG", "ambB", "diffR", "diffG", "diffB"};
    float* values[7] = {&g_emapAlpha, &g_amb[0], &g_amb[1], &g_amb[2], &g_diff[0], &g_diff[1], &g_diff[2]};
    for (int i = 0; i < 7; ++i) {
        GuiControl* light = control(names[i]);
        if (!light) continue;
        if (!g_lightingSlidersInit) light->sliderValue = *values[i];
        else *values[i] = light->sliderValue;
    }
    g_lightingSlidersInit = true;

    // Movement: the show*Action variables at $showMovementSpeed.
    const float left = globalFloat("$showLeftAction", 0), right = globalFloat("$showRightAction", 0);
    const float forward = globalFloat("$showForwardAction", 0), backward = globalFloat("$showBackwardAction", 0);
    const float upSpeed = globalFloat("$showUpAction", 0), down = globalFloat("$showDownAction", 0);
    const float timeScale = globalFloat("$showMovementSpeed", 1.0f) * 25.0f * dt;
    if (!handleMovement(left, right, forward, backward, upSpeed, down, timeScale)) {
        Point3F rightAxis, forwardAxis, upAxis;
        cameraAxes(rightAxis, forwardAxis, upAxis);
        g_camPos = add(g_camPos, mul(rightAxis, (right - left) * timeScale));
        g_camPos = add(g_camPos, mul(forwardAxis, (forward - backward) * timeScale));
        g_camPos = add(g_camPos, mul(upAxis, (upSpeed - down) * timeScale));
    }
    if (auto* t = ts()) {
        t->setGlobal("$showPitch", VMValue(g_camPitch));
        t->setGlobal("$showYaw", VMValue(g_camYaw));
    }
}

void render(Renderer& r, float aspect) {
    if (g_shapes.empty()) return;
    Point3F rightAxis, forwardAxis, upAxis;
    cameraAxes(rightAxis, forwardAxis, upAxis);
    // ShowProcessCameraQuery: 90 degree field of view, 0.1 .. 2100.
    MatrixF projection;
    projection.perspective(Math::DEG2RAD(Math::horizontalFovToVertical(90.0f, aspect)), aspect, 0.1f, 2100.0f);
    r.setProjection(projection);
    MatrixF view;
    view.lookAt(Math::torquePointToYUp(g_camPos), Math::torquePointToYUp(add(g_camPos, forwardAxis)),
                Math::torquePointToYUp(upAxis));
    r.setView(view);

    auto* shader = ShaderManager::getDefaultShader();
    if (shader) shader->bind();
    // The show light: ambient plus the diffuse light's share.
    const float bright = 0.5f * (g_amb[0] + g_amb[1] + g_amb[2]) / 3.0f + 0.5f * (g_diff[0] + g_diff[1] + g_diff[2]) / 3.0f;
    const bool autoDetail = globalBool("$showAutoDetail", false);
    GuiControl* detailSlider = control("showDetailSlider");
    for (auto& sp : g_shapes) {
        Shape& s = *sp;
        r.setModel(modelMatrix(s));
        s.shape.lighting.mode = 0;
        s.shape.lighting.color = {g_amb[0] + g_diff[0] * 0.5f, g_amb[1] + g_diff[1] * 0.5f,
                                  g_amb[2] + g_diff[2] * 0.5f, 1.0f};
        s.shape.emapEnabled = g_emapAlpha > 0.0f;
        int32_t detail = 0;
        if (&s == g_current) {
            if (autoDetail) {
                detail = s.shape.selectDetail();
                if (detailSlider) detailSlider->sliderValue = (float)std::max(0, detail);
            } else if (detailSlider) {
                detail = (int32_t)detailSlider->sliderValue;
            }
            detail = std::clamp(detail, 0, std::max(0, (int)s.shape.details.size() - 1));
            // The detail info lines.
            GuiControl* text1 = control("showDetailInfoText1");
            GuiControl* text2 = control("showDetailInfoText2");
            if (text1 && text2) {
                char buffer[128];
                int polys = 0;
                if (detail < (int)s.shape.details.size())
                    for (int32_t mesh : s.shape.details[(size_t)detail].meshIndices)
                        if (mesh >= 0 && mesh < (int)s.shape.meshes.size())
                            polys += (int)s.shape.meshes[(size_t)mesh].indices.size() / 3;
                const int size = detail < (int)s.shape.details.size() ? (int)s.shape.details[(size_t)detail].size : 0;
                std::snprintf(buffer, sizeof(buffer), "detail level: %d, detail size: %d", detail, size);
                text1->text = buffer;
                const float dist = std::sqrt(dot(sub(s.feet, g_camPos), sub(s.feet, g_camPos)));
                std::snprintf(buffer, sizeof(buffer), "size: %g, polys: %d, dist: %g",
                              dist > 0.0f ? s.shape.boundsRadius() / dist * 1000.0f : 0.0f, polys, dist);
                text2->text = buffer;
            }
        }
        (void)bright;
        if (s.threads.empty()) {
            s.shape.render(detail);
            continue;
        }
        // Thread 0 is the primary sequence; the others blend over it.
        std::vector<DTSShape::BlendThread> blends;
        for (size_t i = 1; i < s.threads.size(); ++i)
            blends.push_back({s.threads[i].sequence, s.threads[i].pos * sequenceDuration(s, s.threads[i].sequence)});
        const Thread& primary = s.threads[0];
        if (primary.fromSequence >= 0 && primary.duration > 0.0f)
            s.shape.transition = {primary.fromSequence, primary.fromPos * sequenceDuration(s, primary.fromSequence),
                                  std::clamp(primary.elapsed / primary.duration, 0.0f, 1.0f)};
        s.shape.renderAnimationIndex(primary.sequence, primary.pos * sequenceDuration(s, primary.sequence),
                                     nullptr, 0, blends.empty() ? nullptr : blends.data(), (int)blends.size(), detail);
        s.shape.transition = {};
    }
}

void registerNatives(TorqueScript& ts) {
    ts.registerNative("showShapeLoad", [](const Args& a) -> VMValue {
        loadShape(arg(a, 0));
        updateThreadControl();
        setDetailSlider();
        return VMValue("");
    });
    // showSequenceLoad(file, [name]): a TSShapeConstructor adds the sequence
    // to the current shape.
    ts.registerNative("showSequenceLoad", [&ts](const Args& a) -> VMValue {
        if (!g_current) return VMValue("");
        std::string file = arg(a, 0);
        if (file.rfind("shapes/", 0) == 0) file = file.substr(7);
        std::string base = g_current->name;
        if (base.rfind("shapes/", 0) == 0) base = base.substr(7);
        const std::string entry = a.size() > 1 ? file + " " + arg(a, 1) : file;
        ts.execute("new TSShapeConstructor() { baseShape=\"" + base + "\";sequence0=\"" + entry + "\"; };",
                   "showSequenceLoad");
        if (Engine::instance().hasGame())
            Engine::instance().game().importShapeSequences(g_current->shape, g_current->name, {entry});
        if (g_current->threads.empty()) newThread(*g_current);
        updateThreadControl();
        return VMValue("");
    });
    ts.registerNative("showSelectSequence", [](const Args&) -> VMValue {
        GuiControl* threadList = control("threadList");
        GuiControl* sequenceList = control("sequenceList");
        if (!g_current || !threadList || !sequenceList) return VMValue("");
        const int th = threadList->selectedRow, seq = sequenceList->selectedRow;
        if (th >= 0 && th < (int)g_current->threads.size() && seq >= 0 &&
            seq < (int)g_current->shape.animations.size()) {
            Thread& t = g_current->threads[(size_t)th];
            if (globalBool("$showTransition", false) && !g_current->shape.animations[(size_t)seq].blend) {
                GuiControl* tpos = control("transitionPosition");
                const float pos = globalBool("$showTransitionSynched", true) || !tpos ? t.pos : tpos->sliderValue;
                t.fromSequence = t.sequence;
                t.fromPos = t.pos;
                t.elapsed = 0.0f;
                t.duration = globalFloat("$showTransitionDuration", 0.2f);
                t.sequence = seq;
                t.pos = pos;
                t.play = globalBool("$showTransitionTargetPlay", true);
            } else {
                t.sequence = seq;
            }
            setSliderValue(control("threadPosition"), t.pos);
        }
        updateThreadControl();
        return VMValue("");
    });
    ts.registerNative("showSetDetailSlider", [](const Args&) -> VMValue { setDetailSlider(); return VMValue(""); });
    ts.registerNative("showUpdateThreadControl", [](const Args&) -> VMValue { updateThreadControl(); return VMValue(""); });
    auto setPlay = [](bool on) {
        return [on](const Args& a) -> VMValue {
            if (!g_current) return VMValue("");
            if (a.empty()) {
                for (auto& t : g_current->threads) t.play = on;
            } else {
                const int i = a[0].toInt();
                if (i >= 0 && i < (int)g_current->threads.size()) g_current->threads[(size_t)i].play = on;
            }
            return VMValue("");
        };
    };
    ts.registerNative("showPlay", setPlay(true));
    ts.registerNative("showStop", setPlay(false));
    ts.registerNative("showSetScale", [](const Args& a) -> VMValue {
        const int i = a.empty() ? -1 : a[0].toInt();
        if (g_current && i >= 0 && i < (int)g_current->threads.size())
            g_current->threads[(size_t)i].scale = a.size() > 1 ? a[1].toFloat() : 1.0f;
        updateThreadControl();
        return VMValue("");
    });
    ts.registerNative("showSetPos", [](const Args& a) -> VMValue {
        const int i = a.empty() ? -1 : a[0].toInt();
        if (g_current && i >= 0 && i < (int)g_current->threads.size())
            g_current->threads[(size_t)i].pos = std::clamp(a.size() > 1 ? a[1].toFloat() : 0.0f, 0.0f, 1.0f);
        return VMValue("");
    });
    ts.registerNative("showNewThread", [](const Args&) -> VMValue {
        if (g_current) newThread(*g_current);
        updateThreadControl();
        return VMValue("");
    });
    ts.registerNative("showDeleteThread", [](const Args& a) -> VMValue {
        const int i = a.empty() ? -1 : a[0].toInt();
        if (g_current && i >= 0 && i < (int)g_current->threads.size())
            g_current->threads.erase(g_current->threads.begin() + i);
        updateThreadControl();
        return VMValue("");
    });
    ts.registerNative("showToggleRoot", [](const Args&) -> VMValue {
        if (g_current) g_current->addGround = !g_current->addGround;
        return VMValue("");
    });
    ts.registerNative("showToggleStick", [](const Args&) -> VMValue {
        if (g_current) g_current->stayGrounded = !g_current->stayGrounded;
        return VMValue("");
    });
    // showSetCamera(t|T): orbit the current shape, else fly freely.
    ts.registerNative("showSetCamera", [](const Args& a) -> VMValue {
        const std::string v = arg(a, 0);
        if (!v.empty() && (v[0] == 't' || v[0] == 'T') && g_current) orbitShape(*g_current, false);
        else g_orbit = false;
        return VMValue("");
    });
    ts.registerNative("showSetKeyboard", [](const Args& a) -> VMValue {
        const std::string v = arg(a, 0);
        g_keyboardControlsShape = !v.empty() && (v[0] == 't' || v[0] == 'T');
        return VMValue("");
    });
    ts.registerNative("showTurnLeft", [](const Args& a) -> VMValue { g_turnLeft = a.empty() ? 0.0f : a[0].toFloat(); return VMValue(""); });
    ts.registerNative("showTurnRight", [](const Args& a) -> VMValue { g_turnRight = a.empty() ? 0.0f : a[0].toFloat(); return VMValue(""); });
    // showSetLightDirection: the light comes from where the camera looks from.
    ts.registerNative("showSetLightDirection", [](const Args&) -> VMValue {
        Point3F rightAxis, forwardAxis, upAxis;
        cameraAxes(rightAxis, forwardAxis, upAxis);
        g_lightDir = mul(forwardAxis, -1.0f);
        return VMValue("");
    });
    // showSetFileList(path, ext, command): the load dialog's list of files
    // under path with that extension; $showFileCommand runs on a pick.
    ts.registerNative("showSetFileList", [](const Args& a) -> VMValue {
        GuiControl* list = control("showFileList");
        if (!list) return VMValue("");
        std::string root = arg(a, 0);
        if (root.rfind("base/", 0) == 0) root = root.substr(5);
        const std::string ext = arg(a, 1);
        std::vector<std::string> files;
        Engine::instance().fs().listFiles((root + "/*." + ext).c_str(), files);
        std::sort(files.begin(), files.end());
        files.erase(std::unique(files.begin(), files.end()), files.end());
        list->listRows.clear();
        list->listRowIds.clear();
        for (size_t i = 0; i < files.size(); ++i) {
            list->listRows.push_back(files[i]);
            list->listRowIds.push_back((int)i);
        }
        list->selectedRow = files.empty() ? -1 : 0;
        if (auto* t = ScriptEngine::instance().ts()) t->setGlobal("$showFileCommand", VMValue(arg(a, 2)));
        return VMValue("");
    });
}

} // namespace ShowTool
