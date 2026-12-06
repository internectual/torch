#pragma once
// ReShade-compatible post-processing: loads .fx effects with the vendored
// reshadefx compiler and a ReShade preset .ini, then runs the enabled
// techniques over the finished 3D scene each frame (before the GUI).
//
// Image convention: internally every image is stored top row first, as
// ReShade's GL back end does with flip_vert_y, so texcoord (0,0) is the top
// left and effects written for ReShade behave the same here.
#include <memory>
#include <string>
#include <vector>

#include "postfx/preset_ini.h"

namespace PostFx {

struct TechniqueInfo {
    std::string name;     // as written in the effect
    std::string effect;   // file name, e.g. "Tint.fx"
    bool enabled = false;
};

struct UniformInfo {
    std::string effect;
    std::string name;
    std::string label;
    std::string type;     // "slider", "drag", "input", "color", "checkbox", ...
    int components = 1;
    bool isBool = false, isInt = false;
    float minimum = 0.0f, maximum = 1.0f, step = 0.0f;
    float value[4] = {0, 0, 0, 0};
};

class Runtime {
public:
    static Runtime& instance();

    // Needs a current GL 4.3+ context. Safe to call once; false = unavailable.
    bool init(int glMajor, int glMinor);
    bool available() const { return available_; }

    // Directories: shaders (.fx/.fxh), textures, presets. Empty keeps defaults.
    void setPaths(const std::string& shaders, const std::string& textures, const std::string& presets);
    // Load a preset by path, or by name relative to the presets directory.
    bool loadPreset(const std::string& nameOrPath);
    bool savePreset(const std::string& nameOrPath);
    void unload();
    void reload();

    void setEnabled(bool on) { enabled_ = on; }
    // Leave the next frame's effects off (a screenshot taken without them).
    void skipNextFrame() { skipNext_ = true; }
    bool enabled() const { return enabled_; }

    // Run the effect chain on the currently bound framebuffer (the finished
    // 3D scene). No-op if nothing is loaded or this frame is being mirrored.
    // A raw screenshot request still expires on this frame when mirrored.
    void render(int width, int height, float frameSeconds, bool mirroredFrame);

    // Introspection and live edits (dev panel, console).
    std::vector<TechniqueInfo> techniques() const;
    bool setTechniqueEnabled(const std::string& name, bool on);
    std::vector<UniformInfo> uniforms() const;
    bool setUniform(const std::string& effect, const std::string& name, const float* value, int count);
    // Compile and link every .fx under the shaders folder (no techniques are
    // enabled). Returns {file, error}; an empty error means it compiled.
    std::vector<std::pair<std::string, std::string>> checkAll();
    std::vector<std::string> listPresets() const;
    // Every .fx under the shaders folders and whether it is loaded. Rescanned
    // at most every couple of seconds.
    std::vector<std::pair<std::string, bool>> availableEffects();
    // Compile an effect that the preset does not list (its techniques start
    // off). Takes effect on the next frame.
    void addEffect(const std::string& file);
    // Copy the effect files and presets that ship with torch (config/reshade-shaders,
    // config/reshade-presets, found next to the working directory or the install) into
    // the shaders and presets folders, leaving any file already there alone. True if
    // `file` (a preset name or an effect path) exists afterwards.
    bool installBundled(const std::string& presetName);
    std::string presetName() const;       // path of the loaded preset, or empty
    std::string presetDirectory() const;  // where presets are listed from
    bool hasPreset() const { return !presetName().empty(); }
    std::string lastError() const;
    // Mouse position in pixels for source="mousepoint".
    void setMouse(float x, float y, bool left) { mouseX_ = x; mouseY_ = y; mouseDown_ = left; }

private:
    Runtime();
    ~Runtime();
    Runtime(const Runtime&) = delete;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool available_ = false;
    bool enabled_ = true;
    bool skipNext_ = false;
    float mouseX_ = 0, mouseY_ = 0;
    bool mouseDown_ = false;
};

}  // namespace PostFx
